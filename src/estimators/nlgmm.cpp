// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "nlgmm.h"

#include "core/threads.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "core/linalg.h"
#include "estimators/logit.h"  // ml_newton_path: the step shell nl's iteration runs in
#include "vcov/vcov.h"

namespace cecon {

namespace {

constexpr int kMaxIter = 200;
constexpr int kMaxHalve = 30;

// Relative change in the objective below which the fit is declared converged.
// Both objectives are sums of squares, so a relative criterion is the scale-free
// one; 1e-13 is a few ulp above the point where the objective stops moving at
// all in double precision.
constexpr double kTolObj = 1e-13;

constexpr double kPi = 3.14159265358979323846;

// Solve A x = rhs for symmetric positive-definite A via la::spd_inverse (which
// overwrites its argument with the inverse). `A` is taken BY VALUE because it is
// destroyed; `Ainv`, when non-null, receives the inverse so a caller can reuse
// the factorisation for a covariance.
bool spd_solve(std::vector<double> A, int k, const std::vector<double>& rhs,
               std::vector<double>* x, std::vector<double>* Ainv) {
    if (la::spd_inverse(A.data(), k) != 0) return false;
    x->assign(static_cast<size_t>(k), 0.0);
    la::matvec(A.data(), k, rhs.data(), x->data());
    if (Ainv) *Ainv = A;
    return true;
}

// Levenberg damping: A += lambda * |diag(A)|, applied ONLY when plain
// Gauss-Newton's normal matrix will not factor.
void damp(std::vector<double>* A, int k, double lambda) {
    for (int i = 0; i < k; ++i) {
        double& d = (*A)[static_cast<size_t>(i) * k + i];
        d += lambda * (std::fabs(d) > 0 ? std::fabs(d) : 1.0);
    }
}

bool all_finite(const std::vector<double>& v) {
    for (double x : v)
        if (!std::isfinite(x)) return false;
    return true;
}

// Gauss-Newton step with the Levenberg escalation. Returns false when even the
// heavily damped system is unsolvable.
bool gn_step(const std::vector<double>& A, int k, const std::vector<double>& rhs,
             std::vector<double>* delta, std::vector<double>* Ainv) {
    if (spd_solve(A, k, rhs, delta, Ainv) && all_finite(*delta)) return true;
    for (double lambda = 1e-8; lambda <= 1e8; lambda *= 100.0) {
        std::vector<double> Ad = A;
        damp(&Ad, k, lambda);
        if (spd_solve(Ad, k, rhs, delta, Ainv) && all_finite(*delta)) return true;
    }
    return false;
}

}  // namespace

void nl_jacobian(const NlResidFn& resid, const std::vector<double>& b, int64_t n, int k,
                 std::vector<double>* J) {
    static const double kCbrtEps = std::cbrt(std::numeric_limits<double>::epsilon());
    J->assign(static_cast<size_t>(n) * static_cast<size_t>(k), 0.0);
    // Column j perturbs only b_j and writes only J[:, j] — no accumulator is shared
    // between columns — so evaluating them concurrently returns the identical Jacobian.
    // The perturbed parameter vectors have to become per-worker (the serial version
    // reused two, resetting the touched entry each time); everything each worker reads
    // besides them is const. (PERFSWEEP H: same class as the numeric Hessians.)
    parallel_for(k, [&](int64_t jj_) {
        const size_t jj = static_cast<size_t>(jj_);
        thread_local std::vector<double> bp, bm;
        bp = b;
        bm = b;
        const double h = kCbrtEps * std::max(std::fabs(b[jj]), 1.0);
        bp[jj] = b[jj] + h;
        bm[jj] = b[jj] - h;
        const double step = bp[jj] - bm[jj];  // the REALIZED step, not 2h — see the header
        double* col = J->data() + jj * static_cast<size_t>(n);
        for (int64_t i = 0; i < n; ++i) col[i] = (resid(bp, i) - resid(bm, i)) / step;
    }, threads_for_work(static_cast<int64_t>(k) * n));
}

// ---------------------------------------------------------------------------
// nl
// ---------------------------------------------------------------------------

NlResult nl_fit(const NlResidFn& resid_in, const double* y, int64_t n,
                const std::vector<double>& b0, const std::vector<std::string>& names,
                const double* w, bool robust) {
    NlResult r;
    r.names = names;
    r.n = n;
    r.k = static_cast<int>(b0.size());
    const int k = r.k;
    if (k == 0) { r.err = "nl: the model has no parameters"; return r; }
    if (n <= k) { r.err = "nl: need more observations than parameters"; return r; }

    // Weighted (BUG-1283): sqrt(w) * e_i(b) turns every sum below into its weighted
    // form -- the SS, J'J = J'WJ, and the robust meat's w e J.
    std::vector<double> sw;
    if (w) {
        sw.resize(static_cast<size_t>(n));
        for (int64_t i = 0; i < n; ++i) sw[static_cast<size_t>(i)] = std::sqrt(w[i]);
    }
    const NlResidFn resid = w ? NlResidFn([&](const std::vector<double>& bb, int64_t i) {
                                    return sw[static_cast<size_t>(i)] * resid_in(bb, i);
                                })
                              : resid_in;

    std::vector<double> b = b0, e(static_cast<size_t>(n));
    auto eval_rss = [&](const std::vector<double>& bb, std::vector<double>* out) {
        double s = 0;
        for (int64_t i = 0; i < n; ++i) {
            const double ei = resid(bb, i);
            if (out) (*out)[static_cast<size_t>(i)] = ei;
            s += ei * ei;
        }
        return s;
    };

    double rss = eval_rss(b, &e);
    if (!std::isfinite(rss)) {
        r.err = "nl: the residual is not finite at the initial values";
        return r;
    }
    r.iters.push_back({rss, false});

    std::vector<double> J, A, g, rhs, delta, Ainv, btry(static_cast<size_t>(k));
    for (int it = 0; it < kMaxIter; ++it) {
        // (J'J) d = -J'e, J = de/db.
        nl_jacobian(resid, b, n, k, &J);
        A.assign(static_cast<size_t>(k) * k, 0.0);
        la::xtx(J.data(), n, k, A.data());
        g.assign(static_cast<size_t>(k), 0.0);
        la::xtv(J.data(), n, k, e.data(), g.data());
        rhs.assign(static_cast<size_t>(k), 0.0);
        for (int j = 0; j < k; ++j) rhs[static_cast<size_t>(j)] = -g[static_cast<size_t>(j)];
        if (!gn_step(A, k, rhs, &delta, &Ainv)) {
            r.err = "nl: singular Gauss-Newton normal matrix (the derivative columns are collinear)";
            return r;
        }

        // Line search: full step, then halve until the objective improves. A step
        // that had to be shortened is Stata's "(backed up)".
        double scale = 1.0, rss_new = rss;
        bool improved = false, backed_up = false;
        for (int h = 0; h <= kMaxHalve; ++h) {
            for (int j = 0; j < k; ++j)
                btry[static_cast<size_t>(j)] = b[static_cast<size_t>(j)] + scale * delta[static_cast<size_t>(j)];
            rss_new = eval_rss(btry, nullptr);
            if (std::isfinite(rss_new) && rss_new < rss) { improved = true; break; }
            scale *= 0.5;
            backed_up = true;
        }
        if (!improved) {
            // The full step and every shortened one failed to improve: this IS the
            // optimum to the precision the objective can express. Stata's log ends
            // the same way — a final "(backed up)" line at an unchanged SS.
            r.iters.push_back({rss, true});
            r.converged = true;
            break;
        }
        b = btry;
        const double prev = rss;
        rss = eval_rss(b, &e);
        r.iters.push_back({rss, backed_up});
        if (std::fabs(prev - rss) <= kTolObj * (std::fabs(prev) + 1.0)) {
            r.converged = true;
            break;
        }
    }

    // Jacobian AT THE OPTIMUM for the covariance and the constant-term test: the
    // loop's last J belongs to the previous b.
    nl_jacobian(resid, b, n, k, &J);
    A.assign(static_cast<size_t>(k) * k, 0.0);
    la::xtx(J.data(), n, k, A.data());
    if (la::spd_inverse(A.data(), k) != 0) {
        r.err = "nl: (J'J) is singular at the converged parameters";
        return r;
    }

    r.beta = b;
    r.rss = rss;
    r.df_r = static_cast<double>(n - k);
    r.sigma2 = r.rss / r.df_r;

    // CONSTANT-TERM DETECTION. de/db_j is identically -1 exactly when b_j enters
    // additively, i.e. when the FITTED function's derivative column is the
    // constant 1 that Stata's note describes.
    //
    // TOLERANCE — measurement overruled the design note here. The note proposed
    // ~1e-12 relative; that is BELOW the noise floor of a central difference.
    // Differencing subtracts two O(1) residuals whose gap is O(h) ~ 1e-5, so the
    // quotient carries a cancellation error of order eps/h ~ 1e-11. On the P7
    // fixture the b0 column deviates from -1 by up to ~1e-11, which a 1e-12 test
    // would reject outright. 1e-8 sits three orders above that noise and orders
    // below any real covariate's variation, so it discriminates without being
    // fooled. tests/unit/test_nlgmm.cpp prints the measured worst deviation.
    constexpr double kConsTol = 1e-8;
    for (int j = 0; j < k && r.cons_param < 0; ++j) {
        const double* col = J.data() + static_cast<size_t>(j) * static_cast<size_t>(n);
        bool constant = true;
        for (int64_t i = 0; i < n && constant; ++i)
            constant = std::fabs((w ? col[i] / sw[static_cast<size_t>(i)] : col[i]) + 1.0) <= kConsTol;
        if (constant) r.cons_param = j;
    }

    double ybar = 0, sumw = 0;
    for (int64_t i = 0; i < n; ++i) {
        ybar += w ? w[i] * y[i] : y[i];
        sumw += w ? w[i] : 1.0;
    }
    ybar /= sumw;
    r.tss = 0;
    for (int64_t i = 0; i < n; ++i) {
        const double d = (r.cons_param >= 0) ? (y[i] - ybar) : y[i];
        r.tss += w ? w[i] * d * d : d * d;
    }
    r.df_t = (r.cons_param >= 0) ? static_cast<double>(n - 1) : static_cast<double>(n);
    r.df_m = (r.cons_param >= 0) ? static_cast<double>(k - 1) : static_cast<double>(k);
    r.mss = r.tss - r.rss;
    r.r2 = (r.tss > 0) ? 1.0 - r.rss / r.tss : 0.0;
    r.r2_adj = (r.tss > 0 && r.df_t > 0 && r.df_r > 0) ? 1.0 - (r.rss / r.df_r) / (r.tss / r.df_t) : 0.0;
    r.rmse = std::sqrt(r.sigma2);
    // "Res. dev." = -2 lnL of the Gaussian NLS model at its ML variance rss/n.
    r.res_dev = static_cast<double>(n) *
                (1.0 + std::log(2.0 * kPi) + std::log(r.rss / static_cast<double>(n)));
    if (w) {
        // Stata's nl: e(dev) = n*(1 + ln(2*pi*rss/n) - mean(ln w)), w normalized.
        double sum_lnw = 0;  // n * mean(ln w)
        for (int64_t i = 0; i < n; ++i) sum_lnw += std::log(w[i]);
        r.res_dev -= sum_lnw;
    }

    r.vcov.assign(static_cast<size_t>(k) * k, 0.0);
    if (robust) {
        // e is sqrt(w)*e and J sqrt(w)*J here, so e_i J_i is the pweighted score.
        std::vector<double> meat(static_cast<size_t>(k) * k);
        hc_meat(J.data(), n, k, e.data(), meat.data());
        la::sandwich(A.data(), meat.data(), k,
                     static_cast<double>(n) / static_cast<double>(n - k), r.vcov.data());
    } else {
        for (size_t idx = 0; idx < r.vcov.size(); ++idx) r.vcov[idx] = r.sigma2 * A[idx];
    }
    r.se.assign(static_cast<size_t>(k), 0.0);
    for (int j = 0; j < k; ++j)
        r.se[static_cast<size_t>(j)] = std::sqrt(std::max(0.0, r.vcov[static_cast<size_t>(j) * k + j]));
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// nl, as Stata runs it (nlgmm.h, NlFitOptions)
// ---------------------------------------------------------------------------

namespace {

// The derivative Stata's nl iterates and builds its covariance on: central
// differences with the step h_j = (|b_j| + c) c rounded to single precision, the
// difference divided by 2 h_j. c is the epsilon() option, by default
// NlFitOptions::kStataEpsilon. A step that rounds to zero gives a zero column.
void nl_jacobian_stata(const NlResidFn& resid, const std::vector<double>& b, int64_t n, int k, double c,
                       std::vector<double>* J) {
    J->assign(static_cast<size_t>(n) * static_cast<size_t>(k), 0.0);
    parallel_for(k, [&](int64_t jj_) {
        const size_t jj = static_cast<size_t>(jj_);
        thread_local std::vector<double> bp, bm;
        bp = b;
        bm = b;
        const double h = static_cast<double>(static_cast<float>((std::fabs(b[jj]) + c) * c));
        if (h == 0.0) return;
        bp[jj] = b[jj] + h;
        bm[jj] = b[jj] - h;
        double* col = J->data() + jj * static_cast<size_t>(n);
        for (int64_t i = 0; i < n; ++i) col[i] = (resid(bp, i) - resid(bm, i)) / (2.0 * h);
    }, threads_for_work(static_cast<int64_t>(k) * n));
}

// nl's criterion for the maximizer: the value -sum w r^2, the gradient
// -sum w r J and A = sum w J J' (Gauss-Newton: the curvature without the
// residuals' second derivatives). r is the unweighted residual, w the
// objective's weight (none: 1). A missing residual makes the value missing; a
// missing derivative makes the point's value missing too (`deriv_missing`).
class NlCriterion final : public MlObjective {
public:
    NlCriterion(const NlResidFn& resid, const double* w, int64_t n, int k, double c)
        : resid_(resid), w_(w), n_(n), k_(k), c_(c), e_(static_cast<size_t>(n)) {}

    double loglik(const std::vector<double>& b) override {
        double s = 0.0;
        for (int64_t i = 0; i < n_; ++i) {
            const double r = resid_(b, i);
            if (!std::isfinite(r)) return std::numeric_limits<double>::quiet_NaN();
            s += w_ ? r * w_[i] * r : r * r;
        }
        return -s;
    }

    double evaluate(const std::vector<double>& b, std::vector<double>& g, std::vector<double>& A) override {
        const size_t k = static_cast<size_t>(k_), n = static_cast<size_t>(n_);
        g.assign(k, 0.0);
        A.assign(k * k, 0.0);
        double s = 0.0;
        for (int64_t i = 0; i < n_; ++i) {
            const double r = resid_(b, i);
            e_[static_cast<size_t>(i)] = r;
            s += w_ ? r * w_[i] * r : r * r;
        }
        if (!std::isfinite(s)) return std::numeric_limits<double>::quiet_NaN();
        nl_jacobian_stata(resid_, b, n_, k_, c_, &J_);
        for (size_t a = 0; a < k; ++a) {
            const double* ja = J_.data() + a * n;
            double ga = 0.0;
            for (size_t i = 0; i < n; ++i) ga += w_ ? e_[i] * w_[i] * ja[i] : e_[i] * ja[i];
            g[a] = -ga;
            for (size_t c = a; c < k; ++c) {
                const double* jc = J_.data() + c * n;
                double acc = 0.0;
                for (size_t i = 0; i < n; ++i) acc += w_ ? ja[i] * w_[i] * jc[i] : ja[i] * jc[i];
                A[a * k + c] = A[c * k + a] = acc;
            }
        }
        for (size_t q = 0; q < k * k; ++q)
            if (!std::isfinite(A[q])) deriv_missing = true;
        for (size_t a = 0; a < k; ++a)
            if (!std::isfinite(g[a])) deriv_missing = true;
        if (deriv_missing) return std::numeric_limits<double>::quiet_NaN();
        return -s;
    }

    bool deriv_missing = false;

private:
    const NlResidFn& resid_;
    const double* w_;
    int64_t n_;
    int k_;
    double c_;
    std::vector<double> e_, J_;
};

// The polishing stage's residuals and derivative at b. With `grad` (the model's
// EXACT derivative, NlFitOptions::resid_grad) one pass over the rows gives each
// residual, its k partials and the size of the terms it is the difference of.
// Without it (an expression with no exact derivative: float() of a parameter), central
// differences on the step h_j = 1e-3 fdScale_j (fdScale: the standard errors at
// Stata's stopping point), shrunk tenfold, at most 8 times, while a column is
// not finite; `mag` is then |e_i|. `finite`: every residual and partial is.
struct NlPolishEval {
    std::vector<double> e, J, mag;  // J column-major, n x k
    bool finite = true;
};

void nl_polish_eval(const NlResidFn& resid, const NlResidGradFn& grad, const std::vector<double>& b,
                    int64_t n, int k, const std::vector<double>& fdScale, NlPolishEval* out) {
    const size_t nn = static_cast<size_t>(n), kk = static_cast<size_t>(k);
    out->e.assign(nn, 0.0);
    out->J.assign(nn * kk, 0.0);
    out->mag.assign(nn, 0.0);
    if (grad) {
        constexpr int64_t kChunk = 2048;
        const int64_t chunks = (n + kChunk - 1) / kChunk;
        parallel_for(chunks, [&](int64_t c) {
            std::vector<double> row(kk);
            const int64_t lo = c * kChunk, hi = std::min(n, lo + kChunk);
            for (int64_t i = lo; i < hi; ++i) {
                double m = 0.0;
                const size_t ii = static_cast<size_t>(i);
                out->e[ii] = grad(b, i, row.data(), &m);
                out->mag[ii] = std::fabs(m);
                for (size_t j = 0; j < kk; ++j) out->J[j * nn + ii] = row[j];
            }
        }, threads_for_work(static_cast<int64_t>(k + 1) * n));
    } else {
        for (int64_t i = 0; i < n; ++i) {
            out->e[static_cast<size_t>(i)] = resid(b, i);
            out->mag[static_cast<size_t>(i)] = std::fabs(out->e[static_cast<size_t>(i)]);
        }
        parallel_for(k, [&](int64_t jj_) {
            const size_t jj = static_cast<size_t>(jj_);
            std::vector<double> bp = b, bm = b;
            double* col = out->J.data() + jj * nn;
            double h = 1e-3 * fdScale[jj];
            for (int tries = 0; tries <= 8; ++tries, h *= 0.1) {
                bp[jj] = b[jj] + h;
                bm[jj] = b[jj] - h;
                const double step = bp[jj] - bm[jj];
                bool ok = step > 0.0;
                for (int64_t i = 0; ok && i < n; ++i) {
                    col[i] = (resid(bp, i) - resid(bm, i)) / step;
                    ok = std::isfinite(col[i]);
                }
                if (ok) return;
            }
            col[0] = std::numeric_limits<double>::quiet_NaN();
        }, threads_for_work(static_cast<int64_t>(k) * n));
    }
    out->finite = true;
    for (double v : out->e) out->finite = out->finite && std::isfinite(v);
    for (double v : out->J) out->finite = out->finite && std::isfinite(v);
}

// The generalized inverse the optimizer takes of the symmetric k x k A (logit.h
// invsym_generalized: a dropped column gives a zero row and column) and the
// number of columns it keeps, the rank.
int nl_ginv(const std::vector<double>& A, int k, std::vector<double>* out) {
    const size_t K = static_cast<size_t>(k);
    if (!invsym_generalized(A, K, *out)) out->assign(K * K, 0.0);
    const std::vector<char> kept = invsym_kept_columns(A, K);
    return static_cast<int>(std::count(kept.begin(), kept.end(), 1));
}

// The residual SS of `resid` at b as a compensated (Neumaier) sum.
double nl_rss(const NlResidFn& resid, int64_t n, const std::vector<double>& b) {
    double s = 0.0, carry = 0.0;
    for (int64_t i = 0; i < n; ++i) {
        const double e = resid(b, i), x = e * e, t = s + x;
        carry += std::fabs(s) >= std::fabs(x) ? (s - t) + x : (x - t) + s;
        s = t;
    }
    return s + carry;
}

// Stage 2 of nl_fit_stata (NlFitOptions::polish, user ruling R2), a damped
// Gauss-Newton run from the iterate Stata's rule accepted, judged by the
// solution rather than by the residual SS:
//  - at each point b, on the exact derivative J of the sqrt(w)-scaled residual e
//    (nl_polish_eval), the full Gauss-Newton step d = -(J'J)^- J'e. Its size
//    s(b) = max_j |d_j| / (|b_j| + se_j), se_j = sqrt((J'J)^-_jj SS/(n-k)) the
//    Gauss-Newton standard error at b, is the distance to the least-squares
//    minimum (zero exactly there) relative to the parameter's own size or, when
//    that is smaller, its statistical scale. A perfect fit (SS = 0, se = 0) falls
//    back to |b_j|, and to the absolute |d_j| where b_j is 0 too; a parameter the
//    inverse dropped has d_j = 0. Any non-finite residual, partial, step or ratio
//    makes s(b) infinite: such a point is never accepted and never "resolved";
//  - the residual SS is a compensated sum; its evaluation noise is taken as
//    N(b) = 4 DBL_EPSILON sum_i |e_i| m_i + 4 n DBL_EPSILON SS (m_i: the size of
//    the terms e_i is the difference of), which near the minimum of a high-R^2
//    fit is far above the true gain of a step;
//  - a trial b + lambda d (lambda = 1, 1/2, ... at most kMaxHalve halvings) is
//    taken when its SS is not above the current one by more than the larger of
//    the two points' N (the guard against real increases) and either its own s
//    is smaller (the solution contracts) or its SS is lower by more than that
//    noise (real progress far from the minimum); none found ends the run;
//  - the run ends when s falls to 1e-15, when s has not reached a new low in 10
//    steps (it then only wanders on rounding), or after 200 steps;
//  - the answer is the point with the smallest s seen (out->s; infinite when no
//    point had a finite one);
//  - s bounds the Gauss-Newton step, not the distance to the minimum: where the
//    residuals' curvature cancels most of J'J (large-residual fits) Gauss-Newton
//    contracts only linearly, s_new = rho s_old, and the distance is about
//    s/(1 - rho). So each accepted step records its ratio s_new / s_old along the
//    path; rho (out->rho) is the largest of the last three ratios on the path to
//    the answer (0 when it is the start). A step taken for SS progress with
//    s_new >= s_old records a ratio >= 1, which leaves the run unresolved unless
//    three later contractions follow. out->est = s / max(1 - rho, kRhoFloor) (0
//    for s = 0) is the linear-convergence extrapolation of the distance -- an
//    estimate built on the Gauss-Newton step, not a bound on the true distance in
//    general. kRhoFloor = 1e-4 (coordinator ruling 2026-12-01, round 5, amended):
//    contraction factors beyond 1 - 1e-4 cannot be told from rounding by this
//    estimate -- at the floor of an exact-derivative run the ratios are
//    1 - 1e-16 noise -- so the estimate is trusted down to 1 - rho = 1e-4 and no
//    further: the test on s tightens from 1e-7 (rho = 0) to 1e-11 (rho at or
//    beyond 1 - 1e-4). A model whose s floor lies between 1e-11 and 1e-7 with a
//    noisy ratio therefore gets the note, which is true of it;
//  - no accepted step on the path to the answer (round 6, coordinator ruling
//    2026-12-01): the contraction is unknown, not zero. On the exact-derivative
//    path, with s above kDone, est = s / kRhoFloor (resolved only for s <= 1e-11):
//    where one step's contraction 1 - mu is below what s can resolve no trial is
//    accepted, and rho = 0 would judge the point on raw s;
//  - the finite-difference fallback (float() of a parameter in the expression):
//    est = s / (1 - rho) when 1 - rho >= kFdRhoMin = 1e-3, else s (such a model's
//    SS is piecewise constant in the rounded parameter: at its s floor, 1e-9 to
//    1e-8 in review4 fn.do's float model, the ratios are noise near 1), and
//    no-step runs are judged on s (a fit sitting at that floor accepts no step).
//    This leaves open: a float()-of-a-parameter model whose contraction is slower
//    than 1 - 1e-3, or which takes no step, is judged on s alone; and s measures
//    the distance to the point where the differenced J is orthogonal to e, which
//    in a large-residual fit is not the minimum (on a smooth model with mu = .05
//    through this path: 1.4e-6 off with s = 1e-10, no note);
//  - out->perfect: the answer's whole SS is within its evaluation noise
//    (SS <= N, both finite), a fit perfect to rounding.
// The caller judges perfect, and est on the finite-difference fallback (coordinator
// rulings 2026-12-01, rounds 5-6); on the exact-derivative path est is reported
// and the Hessian certificate decides (nl_newton, round 7).
constexpr double kRhoFloor = 1e-4;  // the smallest 1 - rho the distance estimate trusts (above)
constexpr double kFdRhoMin = 1e-3;  // the fallback path's smallest informative 1 - rho (above)
struct NlPolishOut {
    double s = std::numeric_limits<double>::infinity();
    double rho = 0.0;
    double est = std::numeric_limits<double>::infinity();
    bool perfect = false;
    int steps = 0;      // steps accepted in the whole run
    int pathSteps = 0;  // steps accepted on the path to the answer
};
std::vector<double> nl_polish(const NlResidFn& resid, const NlResidGradFn& grad, int64_t n, int k,
                              std::vector<double> b, const std::vector<double>& fdScale, NlPolishOut* out) {
    constexpr int kMaxPolish = 200;
    constexpr int kPatience = 10;
    constexpr double kDone = 1e-15;
    constexpr double kEps = std::numeric_limits<double>::epsilon();
    const double inf = std::numeric_limits<double>::infinity();
    const double dof = static_cast<double>(n > k ? n - k : 1);
    struct Point {
        std::vector<double> b, d;
        double f = std::numeric_limits<double>::quiet_NaN(), noise = 0.0, s = std::numeric_limits<double>::infinity();
        std::vector<double> ratios;  // s_new / s_old of the last (at most 3) accepted steps leading here
        int path = 0;                // accepted steps leading here
    };
    int steps = 0;
    NlPolishEval ev;
    std::vector<double> A, g, Ainv;
    auto point_at = [&](const std::vector<double>& bb) {
        Point p;
        p.b = bb;
        p.d.assign(static_cast<size_t>(k), 0.0);
        nl_polish_eval(resid, grad, bb, n, k, fdScale, &ev);
        double sum = 0.0, carry = 0.0, noise = 0.0;  // Neumaier's compensated sum
        for (int64_t i = 0; i < n; ++i) {
            const double ei = ev.e[static_cast<size_t>(i)], x = ei * ei, t = sum + x;
            carry += std::fabs(sum) >= std::fabs(x) ? (sum - t) + x : (x - t) + sum;
            sum = t;
            noise += std::fabs(ei) * ev.mag[static_cast<size_t>(i)];
        }
        p.f = sum + carry;
        p.noise = 4.0 * kEps * noise + 4.0 * static_cast<double>(n) * kEps * std::fabs(p.f);
        if (!ev.finite || !std::isfinite(p.f) || !std::isfinite(p.noise)) return p;
        A.assign(static_cast<size_t>(k) * k, 0.0);
        la::xtx(ev.J.data(), n, k, A.data());
        g.assign(static_cast<size_t>(k), 0.0);
        la::xtv(ev.J.data(), n, k, ev.e.data(), g.data());
        nl_ginv(A, k, &Ainv);
        const double sigma2 = p.f / dof;
        double s = 0.0;
        for (int i = 0; i < k; ++i) {
            double acc = 0;
            for (int j = 0; j < k; ++j) acc -= Ainv[static_cast<size_t>(j) * k + i] * g[static_cast<size_t>(j)];
            p.d[static_cast<size_t>(i)] = acc;
            if (acc == 0.0) continue;
            const double se = std::sqrt(std::max(0.0, Ainv[static_cast<size_t>(i) * k + i]) * sigma2);
            const double scale = std::fabs(bb[static_cast<size_t>(i)]) + se;
            const double q = std::fabs(acc) / (scale > 0.0 ? scale : 1.0);
            if (!(q <= s)) s = q;  // NaN-safe: a NaN q makes s NaN
        }
        p.s = std::isfinite(s) ? s : inf;
        return p;
    };
    Point cur = point_at(b), best = cur;
    int sinceBest = 0;
    for (int it = 0; it < kMaxPolish; ++it) {
        if (it > 0) {
            if (cur.s < best.s) {
                best = cur;
                sinceBest = 0;
            } else if (++sinceBest >= kPatience) {
                break;
            }
        }
        if (!(cur.s > kDone) || !std::isfinite(cur.s)) break;
        double lambda = 1.0;
        bool taken = false;
        std::vector<double> bt(static_cast<size_t>(k));
        for (int h = 0; h <= kMaxHalve && !taken; ++h, lambda *= 0.5) {
            for (int j = 0; j < k; ++j)
                bt[static_cast<size_t>(j)] = cur.b[static_cast<size_t>(j)] + lambda * cur.d[static_cast<size_t>(j)];
            Point t = point_at(bt);
            const double allow = std::max(cur.noise, t.noise);
            if (std::isfinite(t.f) && std::isfinite(t.s) && t.f <= cur.f + allow &&
                (t.s < cur.s || t.f < cur.f - allow)) {
                t.ratios = cur.ratios;
                t.ratios.push_back(cur.s > 0.0 ? t.s / cur.s : (t.s > 0.0 ? inf : 0.0));
                if (t.ratios.size() > 3) t.ratios.erase(t.ratios.begin());
                t.path = cur.path + 1;
                ++steps;
                cur = std::move(t);
                taken = true;
            }
        }
        if (!taken) break;
    }
    if (cur.s < best.s) best = cur;
    out->s = best.s;
    out->rho = 0.0;
    for (double q : best.ratios)
        if (!(q <= out->rho)) out->rho = q;  // NaN-safe
    out->steps = steps;
    out->pathSteps = best.path;
    if (!grad)  // the finite-difference fallback (see above)
        out->est = 1.0 - out->rho >= kFdRhoMin ? best.s / (1.0 - out->rho) : best.s;
    else if (best.s == 0.0)
        out->est = 0.0;
    else if (best.path == 0 && best.s > kDone)  // no step: the contraction is unknown
        out->est = best.s / kRhoFloor;
    else
        out->est = best.s / std::max(1.0 - out->rho, kRhoFloor);
    if (!std::isfinite(out->est)) out->est = inf;
    out->perfect = std::isfinite(best.f) && std::isfinite(best.noise) && best.f <= best.noise;
    return best.b;
}

// Stage 2's Hessian certificate and Newton phase (user ruling 2026-12-01, "넣어";
// coordinator rulings, round 7, rule F; exact-derivative path only). The
// Gauss-Newton polish's answer is certified only by the true Hessian there: its
// step size s is about zero at ANY stationary point (a saddle included) and its
// contraction estimate misses a slow direction whose gradient is near zero
// (review4 r5/flat5.do, mu 1e-7 started 1e-6 off: both resolved 1e-6 off under
// the Gauss-Newton estimate alone). So:
//  - at each point b, with e the sqrt(w)-scaled residual and J = de/db exact
//    (nl_polish_eval), the gradient of SS/2 is g = J'e and its Hessian is
//    H = J'J + sum_i e_i d2e_i/db db' (= J'J - sum_i e_i d2f_i/db db', e = y - f).
//    The second term is a difference of the exact Jacobian along each kept
//    parameter, column j = sum_i e_i (J_i(b + h_j) - J_i(b - h_j)) / (b_j+ - b_j-),
//    symmetrized:
//      - at the Gauss-Newton answer (the certificate, run on every fit of this
//        path, so its cost counts): FORWARD, J_i(b - h_j) replaced by J_i(b), k
//        extra Jacobian passes, h_j = sqrt(DBL_EPSILON) (abs(b_j) + se_j): its
//        truncation (h times the second derivative of J) and rounding
//        (DBL_EPSILON abs(J) / h) are each ~sqrt(DBL_EPSILON) ~ 1.5e-8 of the
//        term's size on the parameter's scale abs(b_j) + se_j;
//      - at the Newton phase's points: CENTRAL, 2k extra passes, h_j =
//        cbrt(DBL_EPSILON) (abs(b_j) + se_j), truncation (h^2 times the third
//        derivative) and rounding each ~DBL_EPSILON^(2/3) ~ 4e-11 -- the phase
//        runs only where the certificate failed, on the slow fits whose Newton
//        steps need the accuracy;
//    the Newton step then carries a relative error of about that accuracy / mu
//    (mu: the smallest eigenvalue of (J'J)^-1 H): 0.15 (forward) or 4e-4
//    (central) at mu = 1e-7;
//  - certified at the Gauss-Newton answer (H positive definite undamped, its
//    scaled Newton step sN <= kPolishResolved): no phase, the answer stands.
//    Otherwise the Newton phase runs from there:
//  - the columns the Gauss-Newton generalized inverse of J'J drops stay fixed
//    (their step is 0); on the kept ones d = -H^-1 g when H factors (Cholesky:
//    positive definite), else Levenberg-Marquardt H + lambda diag(J'J) with lambda
//    from kLmStart, times kLmGrow, up to kLmMax; none factors: no direction. The
//    scaled Newton step sN = max_j abs(d_j) / (abs(b_j) + se_j) (se_j as in s);
//    with H positive definite UNDAMPED it is the distance to the minimum, to H's
//    accuracy;
//  - a trial b + lambda d (lambda = 1, 1/2, ... kMaxHalve halvings) is taken as in
//    the Gauss-Newton polish: its SS not above the current one by more than the
//    larger noise N, and either its SS lower by more than N or its sN smaller;
//  - the run ends at an undamped sN <= 1e-15, when sN has made no new low among
//    the undamped points in kNewtonPatience steps (counted once an undamped
//    point was reached: damped steps toward one are bounded by the cap only),
//    when no step is taken, or after kNewtonMaxSteps steps;
//  - the answer is the undamped (positive definite) point with the smallest sN
//    (out->sN, out->pd); without one, the starting point (out->pd false).
//    out->perfect: the answer's whole SS is within its noise.
// The caller resolves the fit iff out->pd and out->sN <= kPolishResolved (the
// same certificate, at the answer), or out->perfect.
constexpr double kLmStart = 1e-6;    // the first Levenberg-Marquardt lambda (share of diag(J'J))
constexpr double kLmGrow = 10.0;     // its growth while H + lambda diag(J'J) does not factor
constexpr double kLmMax = 1e6;       // its cap: beyond it, no direction
constexpr int kNewtonMaxSteps = 20;  // the Newton phase's step cap
constexpr int kNewtonPatience = 3;   // steps without a new low of the undamped sN
struct NlNewtonOut {
    int steps = 0;  // steps accepted
    double sN = std::numeric_limits<double>::infinity();
    bool pd = false;
    bool perfect = false;
};
std::vector<double> nl_newton(const NlResidFn& resid, const NlResidGradFn& grad, int64_t n, int k,
                              const std::vector<double>& b0, NlNewtonOut* out) {
    constexpr double kDone = 1e-15;
    constexpr double kEps = std::numeric_limits<double>::epsilon();
    const double inf = std::numeric_limits<double>::infinity();
    const double dof = static_cast<double>(n > k ? n - k : 1);
    const size_t K = static_cast<size_t>(k), nn = static_cast<size_t>(n);
    const std::vector<double> noScale(K, 0.0);  // nl_polish_eval's fdScale: unused with grad
    struct Point {
        std::vector<double> b, e, J, A, g, se, d;
        std::vector<char> kept;
        double f = std::numeric_limits<double>::quiet_NaN(), noise = 0.0;
        double sN = std::numeric_limits<double>::infinity();
        bool finite = false, full = false, pd = false;
    };
    NlPolishEval ev;
    // e, J, SS, N, J'J, J'e, the kept columns and se at bb (no Hessian yet)
    auto base_at = [&](const std::vector<double>& bb) {
        Point p;
        p.b = bb;
        nl_polish_eval(resid, grad, bb, n, k, noScale, &ev);
        double sum = 0.0, carry = 0.0, noise = 0.0;
        for (size_t i = 0; i < nn; ++i) {
            const double ei = ev.e[i], x = ei * ei, t = sum + x;
            carry += std::fabs(sum) >= std::fabs(x) ? (sum - t) + x : (x - t) + sum;
            sum = t;
            noise += std::fabs(ei) * ev.mag[i];
        }
        p.f = sum + carry;
        p.noise = 4.0 * kEps * noise + 4.0 * static_cast<double>(n) * kEps * std::fabs(p.f);
        p.finite = ev.finite && std::isfinite(p.f) && std::isfinite(p.noise);
        if (!p.finite) return p;
        p.e = ev.e;
        p.J = ev.J;
        p.A.assign(K * K, 0.0);
        la::xtx(p.J.data(), n, k, p.A.data());
        p.g.assign(K, 0.0);
        la::xtv(p.J.data(), n, k, p.e.data(), p.g.data());
        std::vector<double> Ainv;
        nl_ginv(p.A, k, &Ainv);
        p.kept = invsym_kept_columns(p.A, K);
        p.se.assign(K, 0.0);
        for (size_t j = 0; j < K; ++j)
            p.se[j] = std::sqrt(std::max(0.0, Ainv[j * K + j]) * p.f / dof);
        return p;
    };
    // the Hessian (central or forward differences, above), the Newton (or damped)
    // direction and sN at a base point
    std::vector<double> Jp, Jm;
    auto complete = [&](Point* p, bool central) {
        p->full = true;
        p->d.assign(K, 0.0);
        p->sN = inf;
        p->pd = false;
        if (!p->finite) return;
        std::vector<size_t> ix;
        for (size_t j = 0; j < K; ++j)
            if (p->kept[j]) ix.push_back(j);
        const size_t m = ix.size();
        if (m == 0) return;
        std::vector<double> S(K * K, 0.0), col(K);
        const double c = central ? std::cbrt(kEps) : std::sqrt(kEps);
        for (size_t j : ix) {
            const double h = c * (std::fabs(p->b[j]) + p->se[j]);
            std::vector<double> bp = p->b, bm = p->b;
            bp[j] += h > 0.0 ? h : c;
            if (central) bm[j] -= h > 0.0 ? h : c;
            const double step = bp[j] - bm[j];
            nl_polish_eval(resid, grad, bp, n, k, noScale, &ev);
            if (!ev.finite || !(step > 0.0)) return;
            Jp = ev.J;
            if (!central) {
                Jm = p->J;
            } else {
                nl_polish_eval(resid, grad, bm, n, k, noScale, &ev);
                if (!ev.finite) return;
                Jm = ev.J;
            }
            for (size_t q = 0; q < Jp.size(); ++q) Jp[q] -= Jm[q];
            la::xtv(Jp.data(), n, k, p->e.data(), col.data());
            for (size_t l = 0; l < K; ++l) S[j * K + l] = col[l] / step;  // S(l, j), column-major
        }
        // H on the kept columns, col-major m x m
        std::vector<double> H(m * m), Ad(m), gk(m);
        for (size_t a = 0; a < m; ++a) {
            gk[a] = p->g[ix[a]];
            Ad[a] = p->A[ix[a] * K + ix[a]];
            for (size_t c = 0; c < m; ++c)
                H[c * m + a] = p->A[ix[c] * K + ix[a]] + 0.5 * (S[ix[a] * K + ix[c]] + S[ix[c] * K + ix[a]]);
        }
        if (!all_finite(H) || !all_finite(gk)) return;
        std::vector<double> dk(m), Hinv;
        bool ok = false;
        if (la::spd_inverse((Hinv = H).data(), static_cast<int>(m)) == 0) {
            ok = p->pd = true;
        } else {
            for (double lambda = kLmStart; lambda <= kLmMax && !ok; lambda *= kLmGrow) {
                Hinv = H;
                for (size_t a = 0; a < m; ++a) Hinv[a * m + a] += lambda * (Ad[a] > 0.0 ? Ad[a] : 1.0);
                ok = la::spd_inverse(Hinv.data(), static_cast<int>(m)) == 0;
            }
        }
        if (!ok) return;
        la::matvec(Hinv.data(), static_cast<int>(m), gk.data(), dk.data());
        double s = 0.0;
        for (size_t a = 0; a < m; ++a) {
            const size_t j = ix[a];
            p->d[j] = -dk[a];
            if (p->d[j] == 0.0) continue;
            const double scale = std::fabs(p->b[j]) + p->se[j];
            const double qv = std::fabs(p->d[j]) / (scale > 0.0 ? scale : 1.0);
            if (!(qv <= s)) s = qv;  // NaN-safe
        }
        p->sN = std::isfinite(s) ? s : inf;
        if (!std::isfinite(s)) p->pd = false;
    };
    // the certificate at the Gauss-Newton answer (forward differences)
    Point cur = base_at(b0);
    complete(&cur, false);
    const double f0 = cur.f, n0 = cur.noise;
    const bool finite0 = cur.finite;
    Point best;  // the undamped point with the smallest sN
    if (cur.pd) best = cur;
    int steps = 0, since = 0;
    // certified there: no phase
    const bool certified = cur.pd && cur.sN <= NlFitOptions::kPolishResolved;
    for (int it = 0; it < kNewtonMaxSteps && !certified; ++it) {
        if (cur.pd && !(cur.sN > kDone)) break;
        if (!std::isfinite(cur.sN)) break;
        bool taken = false;
        double lambda = 1.0;
        std::vector<double> bt(K);
        for (int h = 0; h <= kMaxHalve && !taken; ++h, lambda *= 0.5) {
            for (size_t j = 0; j < K; ++j) bt[j] = cur.b[j] + lambda * cur.d[j];
            Point t = base_at(bt);
            if (!t.finite) continue;
            const double allow = std::max(cur.noise, t.noise);
            if (!(t.f <= cur.f + allow)) continue;
            complete(&t, true);
            if (t.f < cur.f - allow || t.sN < cur.sN) {
                cur = std::move(t);
                taken = true;
            }
        }
        if (!taken) break;
        ++steps;
        if (cur.pd && (!best.pd || cur.sN < best.sN)) {
            best = cur;
            since = 0;
        } else if (best.pd && ++since >= kNewtonPatience) {  // damped steps toward a first
            break;                                           // positive definite point: the cap only
        }
    }
    out->steps = steps;
    out->pd = best.pd;
    out->sN = best.pd ? best.sN : inf;
    out->perfect = best.pd ? best.f <= best.noise : finite0 && f0 <= n0;
    return best.pd ? best.b : b0;
}

// The residual SS of `resid` at b (a compensated sum) and its evaluation noise
// N, as nl_polish measures them (its point_at); the terms' sizes m_i from `grad`
// when there is one (its residual is not used), else |e_i|.
void nl_ss_noise(const NlResidFn& resid, const NlResidGradFn& grad, const std::vector<double>& b, int64_t n,
                 int k, double* ss, double* noise) {
    constexpr double kEps = std::numeric_limits<double>::epsilon();
    std::vector<double> row(static_cast<size_t>(k));
    double sum = 0.0, carry = 0.0, mag = 0.0;
    for (int64_t i = 0; i < n; ++i) {
        double m = 0.0;
        const double e = resid(b, i);
        if (grad)
            (void)grad(b, i, row.data(), &m);
        else
            m = std::fabs(e);
        const double x = e * e, t = sum + x;
        carry += std::fabs(sum) >= std::fabs(x) ? (sum - t) + x : (x - t) + sum;
        sum = t;
        mag += std::fabs(e) * std::fabs(m);
    }
    *ss = sum + carry;
    *noise = 4.0 * kEps * mag + 4.0 * static_cast<double>(n) * kEps * std::fabs(*ss);
}

}  // namespace

bool nl_post_polished(double ssPolished, double noisePolished, double ssStata, double noiseStata) {
    return ssPolished <= ssStata + std::max(noisePolished, noiseStata);  // NaN anywhere: Stata's
}

NlResult nl_fit_stata(const NlResidFn& resid_in, const double* y, int64_t n,
                      const std::vector<double>& b0, const std::vector<std::string>& names,
                      const NlFitOptions& opt) {
    using WT = NlFitOptions::WType;
    NlResult r;
    r.names = names;
    r.n = n;
    r.k = static_cast<int>(b0.size());
    const int k = r.k;
    if (k == 0) { r.err = "nl: the model has no parameters"; return r; }
    const double* w = opt.w;
    std::vector<double> sw;
    if (w) {
        sw.resize(static_cast<size_t>(n));
        for (int64_t i = 0; i < n; ++i) sw[static_cast<size_t>(i)] = std::sqrt(w[i]);
    }
    const NlResidFn resid = w ? NlResidFn([&](const std::vector<double>& bb, int64_t i) {
                                    return sw[static_cast<size_t>(i)] * resid_in(bb, i);
                                })
                              : resid_in;

    // ---- stage 1: Stata's iteration -------------------------------------------
    // Gauss-Newton directions in the general optimizer's step shell (logit.h
    // ml_newton_path): a step that lowers the residual SS is run on by 1/8, 1/4,
    // 1/2, ... of itself while that lowers it further; a step that raises it is
    // halved up to 60 times and, failing that, not taken; a point whose inverse
    // drops a column that A itself does not have as zero takes the loaded-diagonal
    // step; the rule (ptol or vtol) and nrtol stops it. e(ic) counts its steps.
    NlCriterion crit(resid_in, w, n, k, opt.epsilon);
    if (!std::isfinite(crit.loglik(b0))) {
        r.err = "initial values not feasible";
        r.err_rc = 1400;
        return r;
    }
    MlMaxOptions mo;
    mo.tol = opt.tolerance;
    mo.ltol = opt.ltolerance;
    mo.nrtol = opt.nrtolerance;
    mo.ignore_nrtol = opt.ignore_nrtol;
    mo.maxiter = opt.maxiter;
    mo.step_forward = true;
    mo.stata_invsym = true;
    const MlPath path = ml_newton_path(crit, b0, mo);
    if (crit.deriv_missing || path.failed) {
        r.err = "could not calculate numerical derivatives -- discontinuous region with missing values "
                "encountered";
        r.err_rc = 430;
        return r;
    }
    for (const double v : path.ilog) r.iters.push_back({-v, false, false});
    r.converged = path.converged;
    r.ic = path.ic;

    // ---- stage 2 (NlFitOptions::polish): to the least-squares minimum ------------
    std::vector<double> b = path.b;
    if (opt.polish && r.converged) {
        // the exact derivative of the sqrt(w)-scaled residual
        NlResidGradFn grad;
        if (opt.resid_grad) {
            if (w)
                grad = [&](const std::vector<double>& bb, int64_t i, double* gr, double* mag) {
                    const double s = sw[static_cast<size_t>(i)];
                    const double ri = opt.resid_grad(bb, i, gr, mag);
                    for (int j = 0; j < k; ++j) gr[j] *= s;
                    *mag *= s;
                    return s * ri;
                };
            else
                grad = opt.resid_grad;
        }
        // without it: the finite difference's scale, the standard errors at
        // Stata's stopping point on Stata's step (Stata's own step where 0)
        std::vector<double> fdScale(static_cast<size_t>(k), 0.0);
        if (!grad) {
            std::vector<double> J0, A0(static_cast<size_t>(k) * k, 0.0), Ai0;
            nl_jacobian_stata(resid, b, n, k, opt.epsilon, &J0);
            la::xtx(J0.data(), n, k, A0.data());
            nl_ginv(A0, k, &Ai0);
            const double s2 = nl_rss(resid, n, b) / static_cast<double>(n > k ? n - k : 1);
            for (int j = 0; j < k; ++j) {
                const double se = std::sqrt(std::max(0.0, Ai0[static_cast<size_t>(j) * k + j]) * s2);
                fdScale[static_cast<size_t>(j)] =
                    se > 0.0 && std::isfinite(se) ? se : opt.epsilon * (std::fabs(b[static_cast<size_t>(j)]) + opt.epsilon);
            }
        }
        NlPolishOut po;
        b = nl_polish(resid, grad, n, k, std::move(b), fdScale, &po);
        r.polish_size = po.est;
        r.polish_s = po.s;
        r.polish_rho = po.rho;
        r.polish_steps = po.steps;
        r.polish_path_steps = po.pathSteps;
        // Resolution (coordinator rulings 2026-12-01 / 02, rounds 5-7). A fit whose
        // whole residual SS is within its evaluation noise (perfect to rounding,
        // whose s has no meaning: se = 0) is resolved. Otherwise, on the
        // exact-derivative path, the Hessian certificate decides (nl_newton, rule
        // F): resolved iff, at the Gauss-Newton answer or else at the Newton
        // phase's answer, the Hessian is positive definite undamped with a scaled
        // Newton step at most kPolishResolved (ten times finer than Stata's own
        // ptol 1e-6), or that answer's whole SS is within its noise. On the
        // finite-difference fallback (no exact derivative, no Hessian) the
        // distance estimate est decides (nl_polish, round 6). Unresolved --
        // e(converged) / e(ic) stay Stata's (Stata ends this fit rc 0, coordinator
        // ruling 2026-11-27); the posted point is the polish's best unless its
        // residual SS is above that of Stata's stopping point by more than the
        // larger noise (nl_post_polished), which is then posted itself; the caller
        // attaches a note.
        bool resolved = po.est <= NlFitOptions::kPolishResolved || po.perfect;
        if (grad && !po.perfect) {
            NlNewtonOut no;
            b = nl_newton(resid, grad, n, k, b, &no);
            r.newton_ran = true;
            r.newton_steps = no.steps;
            r.newton_s = no.sN;
            r.newton_pd = no.pd;
            resolved = (no.pd && no.sN <= NlFitOptions::kPolishResolved) || no.perfect;
        }
        if (!resolved) {
            r.polish_unresolved = true;
            double ssP = 0, nP = 0, ssS = 0, nS = 0;
            nl_ss_noise(resid, grad, b, n, k, &ssP, &nP);
            nl_ss_noise(resid, grad, path.b, n, k, &ssS, &nS);
            if (!nl_post_polished(ssP, nP, ssS, nS)) b = path.b;
        }
    }

    // ---- at the estimate ------------------------------------------------------
    // The residuals, the Jacobian on Stata's step, the normal matrix and its
    // inverse: what the covariance, the constant-term test and the scores read.
    std::vector<double> J, A, Ainv, e(static_cast<size_t>(n));
    nl_jacobian_stata(resid_in, b, n, k, opt.epsilon, &r.jac);
    r.resid.assign(static_cast<size_t>(n), 0.0);
    for (int64_t i = 0; i < n; ++i) r.resid[static_cast<size_t>(i)] = resid_in(b, i);
    // e and J below carry sqrt(w) each, so that J'J = J'WJ.
    J = r.jac;
    double f = 0;
    for (int64_t i = 0; i < n; ++i) {
        const double s = w ? sw[static_cast<size_t>(i)] : 1.0;
        const double ri = r.resid[static_cast<size_t>(i)];
        e[static_cast<size_t>(i)] = s * ri;
        f += w ? ri * w[i] * ri : ri * ri;
        for (int j = 0; j < k; ++j) J[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i)] *= s;
    }
    A.assign(static_cast<size_t>(k) * k, 0.0);
    la::xtx(J.data(), n, k, A.data());
    const int rankA = nl_ginv(A, k, &Ainv);
    // g A^- g' at the estimate (g = J'We): the part of the residual SS the last
    // Gauss-Newton step would still remove.
    double gAg = 0;
    // The residual the robust, cluster and hc VCEs read: that of the linear
    // regression of the residual on the Jacobian, e - J A^- J'e (sqrt(w)-scaled
    // like e). At the least-squares minimum it is e; at the iterate Stata's rule
    // accepts it is not (bank f940e7c9 robust, 35dc503e cluster, 811cc8c8 hc3:
    // with e itself V is 1.2-1.8e-7 off Stata's at Stata's own e(b), with this
    // residual 4e-15).
    std::vector<double> ereg = e;
    {
        std::vector<double> gv(static_cast<size_t>(k), 0.0), step(static_cast<size_t>(k), 0.0);
        la::xtv(J.data(), n, k, e.data(), gv.data());
        for (int a = 0; a < k; ++a)
            for (int c = 0; c < k; ++c) {
                gAg += gv[static_cast<size_t>(a)] * Ainv[static_cast<size_t>(c) * k + a] * gv[static_cast<size_t>(c)];
                step[static_cast<size_t>(a)] += Ainv[static_cast<size_t>(c) * k + a] * gv[static_cast<size_t>(c)];
            }
        for (int64_t i = 0; i < n; ++i)
            for (int j = 0; j < k; ++j)
                ereg[static_cast<size_t>(i)] -=
                    J[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i)] * step[static_cast<size_t>(j)];
    }
    r.beta = b;
    r.rss = f;
    r.rank = rankA;
    // N: the rows; the sum of fweights; the rounded sum of iweights.
    double sumw = 0, sumw0 = 0;
    for (int64_t i = 0; i < n; ++i) {
        sumw += w ? w[i] : 1.0;
        sumw0 += opt.w0 ? opt.w0[i] : 1.0;
    }
    const bool freq = opt.wtype == WT::Fweight || opt.wtype == WT::Iweight;
    const double N = opt.wtype == WT::Fweight ? sumw
                   : opt.wtype == WT::Iweight ? std::round(sumw)
                                              : static_cast<double>(n);
    r.nobs = N;

    // The constant term.
    if (opt.noconstant) r.cons_param = -1;
    else if (opt.hasconstant >= 0) r.cons_param = opt.hasconstant;
    else if (opt.lf_cons >= 0) r.cons_param = opt.lf_cons;
    else {
        const double nEff = freq ? sumw0 : static_cast<double>(n);
        double best = std::numeric_limits<double>::max();
        for (int j = 0; j < k; ++j) {
            const double* col = r.jac.data() + static_cast<size_t>(j) * static_cast<size_t>(n);
            double m = 0;
            for (int64_t i = 0; i < n; ++i) m += (opt.w0 ? opt.w0[i] : 1.0) * col[i];
            m /= sumw0;
            double ss = 0;
            for (int64_t i = 0; i < n; ++i) {
                const double dv = col[i] - m;
                ss += (opt.w0 ? opt.w0[i] : 1.0) * dv * dv;
            }
            const double sd = nEff > 1 ? std::sqrt(ss / sumw0 * nEff / (nEff - 1.0)) : 0.0;
            if (sd < opt.tolerance * (std::fabs(m) + 1e-3) && sd < best) {
                best = sd;
                r.cons_param = j;
            }
        }
    }
    const bool cons = r.cons_param >= 0;

    // Total sum of squares, as nl.ado's summarize sees the dependent variable.
    if (!cons) {
        r.tss = 0;
        for (int64_t i = 0; i < n; ++i) r.tss += (opt.w0 ? opt.w0[i] : 1.0) * y[i] * y[i];
        r.df_t = N;
    } else {
        double ybar = 0;
        for (int64_t i = 0; i < n; ++i) ybar += (opt.w0 ? opt.w0[i] : 1.0) * y[i];
        ybar /= sumw0;
        double ss = 0;
        for (int64_t i = 0; i < n; ++i) {
            const double dv = y[i] - ybar;
            ss += (opt.w0 ? opt.w0[i] : 1.0) * dv * dv;
        }
        if (opt.wtype == WT::Aweight || opt.wtype == WT::Pweight) ss *= static_cast<double>(n) / sumw0;
        else if (opt.wtype == WT::Iweight && sumw0 != 1.0) ss *= (N - 1.0) / (sumw0 - 1.0);
        r.tss = ss;
        r.df_t = N - 1.0;
    }
    r.tss *= opt.tss_scale;
    r.df_m = static_cast<double>(rankA) - (cons ? 1.0 : 0.0);
    r.df_r = r.df_t - r.df_m;
    r.sigma2 = r.rss / r.df_r;  // e(msr)
    r.rmse = std::sqrt(r.sigma2);
    r.mss = r.tss - r.rss;
    r.r2 = 1.0 - r.rss / r.tss;

    // ---- the covariance ---------------------------------------------------------
    // The model-based one, times (J'WJ)^-1: the residual SS less what one more
    // Gauss-Newton step would remove (g A^- g'), over N - k, as the optimizer
    // scales its Gauss-Newton variance; nl's own rescaling when the normal matrix
    // dropped a column, the residual SS over N - rank.
    const double s2 = rankA < k ? r.rss / (N - static_cast<double>(rankA))
                                : (r.rss - gAg) / (N - static_cast<double>(k));
    if (!(N - static_cast<double>(rankA < k ? rankA : k) > 0)) {
        r.err = "nl: the variance needs more observations (" + std::to_string(static_cast<int64_t>(N)) +
                ") than parameters (" + std::to_string(k) + ")";
        r.err_rc = 2001;
        return r;
    }
    const size_t kk = static_cast<size_t>(k) * static_cast<size_t>(k);
    r.vcov.assign(kk, 0.0);
    auto sandwich_of = [&](const std::vector<double>& meat, double factor) {
        std::vector<double> T(kk, 0.0);
        for (int i = 0; i < k; ++i)
            for (int j = 0; j < k; ++j) {
                double acc = 0;
                for (int l = 0; l < k; ++l)
                    acc += Ainv[static_cast<size_t>(l) * k + i] * meat[static_cast<size_t>(j) * k + l];
                T[static_cast<size_t>(j) * k + i] = acc;
            }
        for (int i = 0; i < k; ++i)
            for (int j = 0; j < k; ++j) {
                double acc = 0;
                for (int l = 0; l < k; ++l)
                    acc += T[static_cast<size_t>(l) * k + i] * Ainv[static_cast<size_t>(j) * k + l];
                r.vcov[static_cast<size_t>(j) * k + i] = factor * acc;
            }
    };
    const double kd = static_cast<double>(k);
    if (opt.vce == "gnr") {
        for (size_t q = 0; q < kk; ++q) r.vcov[q] = s2 * Ainv[q];
    } else if (opt.vce == "robust" || opt.vce == "cluster") {
        // Scores w e J, e the regression residual `ereg` (it and J carry sqrt(w)
        // each); a frequency weight counts its row w times, i.e. w (e J)(e J)'.
        std::vector<double> meat(kk, 0.0), sc(static_cast<size_t>(k));
        std::vector<std::vector<double>> sums;
        if (opt.vce == "cluster") {
            int64_t G = 0;
            for (int64_t i = 0; i < n; ++i) G = std::max(G, opt.cluster[i] + 1);
            sums.assign(static_cast<size_t>(G), std::vector<double>(static_cast<size_t>(k), 0.0));
            r.n_clust = G;
            // The G/(G-1) factor is undefined for one cluster: refused, as vcov.cpp
            // refuses it for the linear models (user ruling 2026-07-10).
            if (G < 2) {
                r.err = "insufficient clusters: vce(cluster) requires at least 2 clusters, but the cluster "
                        "variable has " + std::to_string(G);
                return r;
            }
        }
        for (int64_t i = 0; i < n; ++i) {
            for (int j = 0; j < k; ++j)
                sc[static_cast<size_t>(j)] =
                    ereg[static_cast<size_t>(i)] * J[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i)];
            if (opt.vce == "cluster") {
                auto& t = sums[static_cast<size_t>(opt.cluster[i])];
                for (int j = 0; j < k; ++j) t[static_cast<size_t>(j)] += sc[static_cast<size_t>(j)];
                continue;
            }
            const double c = (freq && w) ? 1.0 / w[i] : 1.0;
            for (int a = 0; a < k; ++a)
                for (int bq = 0; bq < k; ++bq)
                    meat[static_cast<size_t>(bq) * k + a] += c * sc[static_cast<size_t>(a)] * sc[static_cast<size_t>(bq)];
        }
        double factor = N / (N - kd);
        if (opt.vce == "cluster") {
            for (const auto& t : sums)
                for (int a = 0; a < k; ++a)
                    for (int bq = 0; bq < k; ++bq)
                        meat[static_cast<size_t>(bq) * k + a] += t[static_cast<size_t>(a)] * t[static_cast<size_t>(bq)];
            const double G = static_cast<double>(r.n_clust);
            factor = G / (G - 1.0) * (N - 1.0) / (N - kd);
        }
        sandwich_of(meat, factor);
    } else if (opt.vce == "hc2" || opt.vce == "hc3") {
        // regress of the residual on the derivative columns, hc2 / hc3: the
        // squared residual over (1 - h) or (1 - h)^2, no further factor.
        const double pw = opt.vce == "hc2" ? 1.0 : 2.0;
        std::vector<double> meat(kk, 0.0), Ji(static_cast<size_t>(k));
        for (int64_t i = 0; i < n; ++i) {
            for (int j = 0; j < k; ++j)
                Ji[static_cast<size_t>(j)] = J[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i)];
            double h = 0;
            for (int a = 0; a < k; ++a)
                for (int bq = 0; bq < k; ++bq)
                    h += Ji[static_cast<size_t>(a)] * Ainv[static_cast<size_t>(bq) * k + a] * Ji[static_cast<size_t>(bq)];
            const double ei = ereg[static_cast<size_t>(i)];
            const double c = ei * ei / std::pow(1.0 - h, pw);
            for (int a = 0; a < k; ++a)
                for (int bq = 0; bq < k; ++bq)
                    meat[static_cast<size_t>(bq) * k + a] += c * Ji[static_cast<size_t>(a)] * Ji[static_cast<size_t>(bq)];
        }
        sandwich_of(meat, 1.0);
    } else {
        r.err = "nl: unknown vce '" + opt.vce + "'";
        return r;
    }
    if (opt.vce != "gnr") {
        r.vcov_mb.assign(kk, 0.0);
        // nl.ado: the optimizer's Gauss-Newton variance ((RSS - g A^- g')/(N-k)
        // A^-) over the residual variance RSS/df_r, i.e. A^- (RSS - g A^- g')/RSS
        // (bank f940e7c9, 811cc8c8 at Stata's e(b): 4e-16 with the factor, 6.8e-12
        // without); 1 at the least-squares minimum.
        const double mbFactor = r.rss > 0 ? (r.rss - gAg) / r.rss : 1.0;
        for (size_t q = 0; q < kk; ++q) r.vcov_mb[q] = Ainv[q] * opt.mb_scale * mbFactor;
    }
    if (opt.vce == "cluster") {
        r.df_r = static_cast<double>(r.n_clust) - 1.0;
        r.df_t = static_cast<double>(r.n_clust);
    }
    r.r2_adj = 1.0 - (1.0 - r.r2) * r.df_t / r.df_r;

    double mlw = 0;  // mean log of the weight over its mean
    if (w) {
        const double mw = sumw / static_cast<double>(n);
        for (int64_t i = 0; i < n; ++i) mlw += std::log(w[i] / mw);
        mlw /= static_cast<double>(n);
    }
    r.res_dev = N * (1.0 + std::log(2.0 * kPi * r.rss / N) - mlw);
    r.se.assign(static_cast<size_t>(k), 0.0);
    for (int j = 0; j < k; ++j)
        r.se[static_cast<size_t>(j)] = std::sqrt(std::max(0.0, r.vcov[static_cast<size_t>(j) * k + j]));
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// gmm
// ---------------------------------------------------------------------------

GmmResult gmm_fit(const NlResidFn& resid, const double* Z, int64_t n, int L,
                  const std::vector<double>& b0, const std::vector<std::string>& names) {
    GmmResult r;
    r.names = names;
    r.n = n;
    r.k = static_cast<int>(b0.size());
    r.n_moments = L;
    const int k = r.k;
    if (k == 0) { r.err = "gmm: the model has no parameters"; return r; }
    if (L < k) { r.err = "gmm: the model needs at least as many moments as parameters"; return r; }
    if (n <= k) { r.err = "gmm: need more observations than parameters"; return r; }
    const double N = static_cast<double>(n);
    const size_t Lz = static_cast<size_t>(L);

    // W = (Z'Z/N)^-1 — Stata's winitial(unadjusted), which `onestep` leaves in place.
    std::vector<double> W(Lz * Lz, 0.0);
    la::xtx(Z, n, L, W.data());
    for (double& w : W) w /= N;
    if (la::spd_inverse(W.data(), L) != 0) {
        r.err = "gmm: the instrument cross-product Z'Z is singular";
        return r;
    }

    std::vector<double> e(static_cast<size_t>(n)), gm(Lz);
    auto moments = [&](const std::vector<double>& bb) {
        for (int64_t i = 0; i < n; ++i) e[static_cast<size_t>(i)] = resid(bb, i);
        gm.assign(Lz, 0.0);
        la::xtv(Z, n, L, e.data(), gm.data());
        for (double& v : gm) v /= N;
    };
    auto quad = [&](const std::vector<double>& v) {
        double q = 0;
        for (int a = 0; a < L; ++a) {
            double s = 0;
            for (int c = 0; c < L; ++c) s += W[static_cast<size_t>(a) * Lz + c] * v[static_cast<size_t>(c)];
            q += v[static_cast<size_t>(a)] * s;
        }
        return q;
    };

    // G = (1/N) Z' de/db'   — L x k, column-major (G[j*L + m] is row m, col j).
    std::vector<double> J;
    auto build_G = [&](const std::vector<double>& bb, std::vector<double>* G) {
        nl_jacobian(resid, bb, n, k, &J);
        G->assign(Lz * static_cast<size_t>(k), 0.0);
        for (int j = 0; j < k; ++j) {
            const double* dcol = J.data() + static_cast<size_t>(j) * static_cast<size_t>(n);
            double* gcol = G->data() + static_cast<size_t>(j) * Lz;
            la::xtv(Z, n, L, dcol, gcol);
            for (int m = 0; m < L; ++m) gcol[m] /= N;
        }
    };
    // GW = G'W  (k x L, GW[j*L + c] is row j, col c) and A = (G'W) G  (k x k).
    auto build_GW_A = [&](const std::vector<double>& G, std::vector<double>* GW,
                          std::vector<double>* A) {
        GW->assign(static_cast<size_t>(k) * Lz, 0.0);
        for (int j = 0; j < k; ++j)
            for (int c = 0; c < L; ++c) {
                double s = 0;
                for (int m = 0; m < L; ++m)
                    s += G[static_cast<size_t>(j) * Lz + m] * W[static_cast<size_t>(m) * Lz + c];
                (*GW)[static_cast<size_t>(j) * Lz + c] = s;
            }
        A->assign(static_cast<size_t>(k) * k, 0.0);
        for (int j = 0; j < k; ++j)
            for (int c = 0; c < k; ++c) {
                double s = 0;
                for (int m = 0; m < L; ++m)
                    s += (*GW)[static_cast<size_t>(j) * Lz + m] * G[static_cast<size_t>(c) * Lz + m];
                (*A)[static_cast<size_t>(j) * k + c] = s;
            }
    };

    std::vector<double> b = b0;
    moments(b);
    double q = quad(gm);
    if (!std::isfinite(q)) {
        r.err = "gmm: the moment conditions are not finite at the initial values";
        return r;
    }
    r.iters.push_back({q, false});

    std::vector<double> G, GW, A, rhs, delta, Ainv, btry(static_cast<size_t>(k));
    for (int it = 0; it < kMaxIter; ++it) {
        build_G(b, &G);
        build_GW_A(G, &GW, &A);
        rhs.assign(static_cast<size_t>(k), 0.0);
        for (int j = 0; j < k; ++j) {
            double s = 0;
            for (int m = 0; m < L; ++m) s += GW[static_cast<size_t>(j) * Lz + m] * gm[static_cast<size_t>(m)];
            rhs[static_cast<size_t>(j)] = -s;
        }
        if (!gn_step(A, k, rhs, &delta, &Ainv)) {
            r.err = "gmm: singular G'WG (the moment conditions do not identify the parameters)";
            return r;
        }

        double scale = 1.0, q_new = q;
        bool improved = false, backed_up = false;
        for (int h = 0; h <= kMaxHalve; ++h) {
            for (int j = 0; j < k; ++j)
                btry[static_cast<size_t>(j)] = b[static_cast<size_t>(j)] + scale * delta[static_cast<size_t>(j)];
            moments(btry);
            q_new = quad(gm);
            if (std::isfinite(q_new) && q_new < q) { improved = true; break; }
            scale *= 0.5;
            backed_up = true;
        }
        if (!improved) {
            r.iters.push_back({q, true});
            r.converged = true;
            break;
        }
        b = btry;
        const double prev = q;
        q = q_new;
        r.iters.push_back({q, backed_up});
        if (std::fabs(prev - q) <= kTolObj * (std::fabs(prev) + 1.0)) {
            r.converged = true;
            break;
        }
    }

    // Covariance at the optimum — recomputed rather than reused from the loop,
    // whose last G belongs to the previous b.
    moments(b);
    q = quad(gm);
    build_G(b, &G);
    build_GW_A(G, &GW, &A);
    std::vector<double> bread = A;  // G'WG
    if (la::spd_inverse(bread.data(), k) != 0) {
        r.err = "gmm: G'WG is singular at the converged parameters";
        return r;
    }

    // S = (1/N) sum_i e_i^2 z_i z_i'   (L x L)
    std::vector<double> S(Lz * Lz, 0.0);
    for (int64_t i = 0; i < n; ++i) {
        const double w = e[static_cast<size_t>(i)] * e[static_cast<size_t>(i)];
        for (int aa = 0; aa < L; ++aa) {
            const double za = w * Z[static_cast<size_t>(aa) * static_cast<size_t>(n) + i];
            for (int bb = 0; bb < L; ++bb)
                S[static_cast<size_t>(aa) * Lz + bb] += za * Z[static_cast<size_t>(bb) * static_cast<size_t>(n) + i];
        }
    }
    for (double& v : S) v /= N;

    // meat = (G'W) S (G'W)'   (k x k)
    std::vector<double> SW(static_cast<size_t>(k) * Lz, 0.0), meat(static_cast<size_t>(k) * k, 0.0);
    for (int j = 0; j < k; ++j)
        for (int c = 0; c < L; ++c) {
            double s = 0;
            for (int m = 0; m < L; ++m)
                s += GW[static_cast<size_t>(j) * Lz + m] * S[static_cast<size_t>(m) * Lz + c];
            SW[static_cast<size_t>(j) * Lz + c] = s;
        }
    for (int j = 0; j < k; ++j)
        for (int c = 0; c < k; ++c) {
            double s = 0;
            for (int m = 0; m < L; ++m)
                s += SW[static_cast<size_t>(j) * Lz + m] * GW[static_cast<size_t>(c) * Lz + m];
            meat[static_cast<size_t>(j) * k + c] = s;
        }

    // V = (1/N) bread * meat * bread. NO small-sample factor (see the header).
    r.vcov.assign(static_cast<size_t>(k) * k, 0.0);
    std::vector<double> tmp(static_cast<size_t>(k) * k, 0.0);
    la::sandwich(bread.data(), meat.data(), k, 1.0 / N, r.vcov.data(), tmp.data());

    r.beta = b;
    r.q = q;
    r.se.assign(static_cast<size_t>(k), 0.0);
    for (int j = 0; j < k; ++j)
        r.se[static_cast<size_t>(j)] = std::sqrt(std::max(0.0, r.vcov[static_cast<size_t>(j) * k + j]));
    r.ok = true;
    return r;
}


// ---------------------------------------------------------------------------
// gmm (full)
// ---------------------------------------------------------------------------

namespace {

// d e_i / d b_j for one equation. A residual that is a polynomial of degree <= 2
// in b_j (every linear-combination moment) has an EXACT central difference at
// any step, so the column is taken with the unit-scale step H = max(|b_j|, 1),
// whose rounding error eps*|e|/H is ~1e5 times below the small step's; the
// column is accepted only when the steps H and 2H agree to rounding on every
// row (a cubic or worse term would separate them). Otherwise the small-step
// central difference of nl_jacobian is used.
void gmm_jacobian(const GmmEqResidFn& resid, int eq, const std::vector<double>& b, int64_t n,
                  int k, std::vector<double>* J) {
    static const double kCbrtEps = std::cbrt(std::numeric_limits<double>::epsilon());
    const double eps = std::numeric_limits<double>::epsilon();
    J->assign(static_cast<size_t>(n) * static_cast<size_t>(k), 0.0);
    std::vector<double> bp = b, bm = b, bp2 = b, bm2 = b;
    for (int j = 0; j < k; ++j) {
        const size_t jj = static_cast<size_t>(j);
        double* col = J->data() + jj * static_cast<size_t>(n);
        const double H = std::max(std::fabs(b[jj]), 1.0);
        bp[jj] = b[jj] + H;
        bm[jj] = b[jj] - H;
        bp2[jj] = b[jj] + 2 * H;
        bm2[jj] = b[jj] - 2 * H;
        const double st1 = bp[jj] - bm[jj], st2 = bp2[jj] - bm2[jj];
        bool linear = true;
        for (int64_t i = 0; i < n && linear; ++i) {
            const double fp = resid(eq, bp, i), fm = resid(eq, bm, i);
            const double fp2 = resid(eq, bp2, i), fm2 = resid(eq, bm2, i);
            const double d1 = (fp - fm) / st1, d2 = (fp2 - fm2) / st2;
            const double noise =
                64 * eps * (std::fabs(fp) + std::fabs(fm) + std::fabs(fp2) + std::fabs(fm2)) / H;
            if (!std::isfinite(d1) || !std::isfinite(d2) ||
                std::fabs(d1 - d2) > noise + 1e-12 * std::fabs(d1))
                linear = false;
            else
                col[i] = d1;
        }
        if (!linear) {
            const double h = kCbrtEps * std::max(std::fabs(b[jj]), 1.0);
            bp[jj] = b[jj] + h;
            bm[jj] = b[jj] - h;
            const double step = bp[jj] - bm[jj];
            for (int64_t i = 0; i < n; ++i) col[i] = (resid(eq, bp, i) - resid(eq, bm, i)) / step;
        }
        bp[jj] = bm[jj] = bp2[jj] = bm2[jj] = b[jj];
    }
}

double mreldif(const std::vector<double>& a, const std::vector<double>& b) {
    double m = 0;
    for (size_t i = 0; i < a.size(); ++i) m = std::max(m, std::fabs(a[i] - b[i]) / (std::fabs(b[i]) + 1.0));
    return m;
}


// Householder QR of the m x c col-major matrix B (m >= c not required): returns the
// c x c upper-triangular R with B'B = R'R (row j of R in R[j*c + ...], row-major).
// `extra` columns appended to B are transformed alongside (their first c entries
// returned in *qtExtra, c x e row-major) -- Q'd for a least-squares solve.
std::vector<double> householder_r(std::vector<double> B, int64_t m, int c, int e,
                                  std::vector<double>* qtExtra) {
    const int tot = c + e;
    auto at = [&](int64_t i, int j) -> double& { return B[static_cast<size_t>(j) * static_cast<size_t>(m) + static_cast<size_t>(i)]; };
    const int steps = static_cast<int>(std::min<int64_t>(m, c));
    std::vector<double> v(static_cast<size_t>(m));
    for (int j = 0; j < steps; ++j) {
        double norm = 0, scale = 0;
        for (int64_t i = j; i < m; ++i) scale = std::max(scale, std::fabs(at(i, j)));
        if (scale == 0) continue;
        for (int64_t i = j; i < m; ++i) { const double t = at(i, j) / scale; norm += t * t; }
        norm = scale * std::sqrt(norm);
        const double alpha = at(j, j) > 0 ? -norm : norm;
        for (int64_t i = j; i < m; ++i) v[static_cast<size_t>(i)] = at(i, j);
        v[static_cast<size_t>(j)] -= alpha;
        double vv = 0;
        for (int64_t i = j; i < m; ++i) vv += v[static_cast<size_t>(i)] * v[static_cast<size_t>(i)];
        if (vv == 0) continue;
        for (int col = j; col < tot; ++col) {
            double d = 0;
            for (int64_t i = j; i < m; ++i) d += v[static_cast<size_t>(i)] * at(i, col);
            const double f = 2 * d / vv;
            for (int64_t i = j; i < m; ++i) at(i, col) -= f * v[static_cast<size_t>(i)];
        }
    }
    std::vector<double> R(static_cast<size_t>(c) * static_cast<size_t>(c), 0.0);
    for (int a = 0; a < steps; ++a)
        for (int b = a; b < c; ++b) R[static_cast<size_t>(a) * static_cast<size_t>(c) + static_cast<size_t>(b)] = at(a, b);
    if (qtExtra) {
        qtExtra->assign(static_cast<size_t>(c) * static_cast<size_t>(e), 0.0);
        for (int a = 0; a < steps; ++a)
            for (int x = 0; x < e; ++x) (*qtExtra)[static_cast<size_t>(a) * static_cast<size_t>(e) + static_cast<size_t>(x)] = at(a, c + x);
    }
    return R;
}

// Inverse of the c x c upper-triangular R (row-major); false when singular to rounding.
bool upper_inverse(const std::vector<double>& R, int c, std::vector<double>* Ri) {
    double dmax = 0;
    for (int j = 0; j < c; ++j) dmax = std::max(dmax, std::fabs(R[static_cast<size_t>(j) * static_cast<size_t>(c) + static_cast<size_t>(j)]));
    Ri->assign(static_cast<size_t>(c) * static_cast<size_t>(c), 0.0);
    for (int j = 0; j < c; ++j) {
        const double d = R[static_cast<size_t>(j) * static_cast<size_t>(c) + static_cast<size_t>(j)];
        if (!(std::fabs(d) > dmax * 1e-15)) return false;
    }
    for (int col = 0; col < c; ++col)
        for (int row = col; row >= 0; --row) {
            double s = row == col ? 1.0 : 0.0;
            for (int t = row + 1; t <= col; ++t)
                s -= R[static_cast<size_t>(row) * static_cast<size_t>(c) + static_cast<size_t>(t)] *
                     (*Ri)[static_cast<size_t>(t) * static_cast<size_t>(c) + static_cast<size_t>(col)];
            (*Ri)[static_cast<size_t>(row) * static_cast<size_t>(c) + static_cast<size_t>(col)] =
                s / R[static_cast<size_t>(row) * static_cast<size_t>(c) + static_cast<size_t>(row)];
        }
    return true;
}

}  // namespace

// The weight matrices enter only through square roots: every S is formed as B'B/N
// from its rows B (sqrt(omega_i) h_i, the cluster sums u_g, sqrt(w_i) sigma z_i), and
// W = S^-1 = R^-1 R^-T from the QR of B, so a Gauss-Newton step is the
// least-squares solve of the whitened system R^-T (g + G d) and (G'WG)^-1 comes
// from a second QR. Forming S and inverting it squares the conditioning: with
// five clusters and five moments (bank 9aa98f1b) cond(S) is ~2e13 and the explicit
// inverse lost e(V) at 5e-6, the square-root form agrees with StataBE to 2.5e-8.
GmmExResult gmm_fit_ex(const GmmExSpec& sp) {
    GmmExResult r;
    const int M = sp.M;
    const int64_t n = sp.n;
    const int k = static_cast<int>(sp.b0.size());
    r.k = k;
    std::vector<int> off(static_cast<size_t>(M) + 1, 0);
    for (int m = 0; m < M; ++m) off[static_cast<size_t>(m) + 1] = off[static_cast<size_t>(m)] + sp.L[static_cast<size_t>(m)];
    const int L = off[static_cast<size_t>(M)];
    r.Ltot = L;
    const size_t Lz = static_cast<size_t>(L), kz = static_cast<size_t>(k), nz = static_cast<size_t>(n);
    if (k == 0) { r.err = "gmm: the model has no parameters"; r.err_code = "bad_input"; return r; }
    if (L < k) {
        r.err = "model is not identified; there are more parameters, " + std::to_string(k) +
                ", than instruments, " + std::to_string(L);
        r.err_code = "not_identified";
        return r;
    }
    const double Nw = sp.Nw, sqN = std::sqrt(Nw);
    auto wt = [&](int64_t i) { return sp.w ? sp.w[i] : 1.0; };
    auto om = [&](int64_t i) { return sp.omega ? sp.omega[i] : 1.0; };
    auto zv = [&](int m, int l, int64_t i) {
        return sp.Z[static_cast<size_t>(m)][static_cast<size_t>(l) * nz + static_cast<size_t>(i)];
    };
    auto Lm = [&](int m) { return sp.L[static_cast<size_t>(m)]; };
    auto Om = [&](int m) { return off[static_cast<size_t>(m)]; };

    std::vector<double> e(static_cast<size_t>(M) * nz), gm(Lz), tmp(nz);
    auto residuals = [&](const std::vector<double>& b) {
        for (int m = 0; m < M; ++m)
            for (int64_t i = 0; i < n; ++i) e[static_cast<size_t>(m) * nz + static_cast<size_t>(i)] = sp.resid(m, b, i);
    };
    auto moments = [&]() {
        for (int m = 0; m < M; ++m) {
            const double* em = e.data() + static_cast<size_t>(m) * nz;
            for (int64_t i = 0; i < n; ++i) tmp[static_cast<size_t>(i)] = wt(i) * em[i];
            for (int l = 0; l < Lm(m); ++l)
                gm[static_cast<size_t>(Om(m) + l)] = la::dot(sp.Z[static_cast<size_t>(m)] + static_cast<size_t>(l) * nz, tmp.data(), n) / Nw;
        }
    };
    std::vector<double> Jm;
    auto build_G = [&](const std::vector<double>& b, std::vector<double>* G) {  // L x k col-major
        G->assign(Lz * kz, 0.0);
        for (int m = 0; m < M; ++m) {
            gmm_jacobian(sp.resid, m, b, n, k, &Jm);
            for (int j = 0; j < k; ++j) {
                const double* dc = Jm.data() + static_cast<size_t>(j) * nz;
                for (int64_t i = 0; i < n; ++i) tmp[static_cast<size_t>(i)] = wt(i) * dc[i];
                for (int l = 0; l < Lm(m); ++l)
                    (*G)[static_cast<size_t>(j) * Lz + static_cast<size_t>(Om(m) + l)] =
                        la::dot(sp.Z[static_cast<size_t>(m)] + static_cast<size_t>(l) * nz, tmp.data(), n) / Nw;
            }
        }
    };
    // Rows B of an S estimate (S = B'B / N), col-major rows x L. type: 0 robust,
    // 1 unadjusted, 2 cluster, 3 the winitial(unadjusted) Z'Z/N (4: independent).
    auto build_B = [&](int type, const int64_t* clus, int64_t* rowsOut) -> std::vector<double> {
        std::vector<double> B;
        if (type == 0) {
            B.assign(nz * Lz, 0.0);
            for (int m = 0; m < M; ++m) {
                const double* em = e.data() + static_cast<size_t>(m) * nz;
                for (int l = 0; l < Lm(m); ++l)
                    for (int64_t i = 0; i < n; ++i)
                        B[static_cast<size_t>(Om(m) + l) * nz + static_cast<size_t>(i)] = std::sqrt(om(i)) * zv(m, l, i) * em[i];
            }
            *rowsOut = n;
        } else if (type == 2) {
            int64_t G = 0;
            for (int64_t i = 0; i < n; ++i) G = std::max(G, clus[i] + 1);
            B.assign(static_cast<size_t>(G) * Lz, 0.0);
            for (int m = 0; m < M; ++m) {
                const double* em = e.data() + static_cast<size_t>(m) * nz;
                for (int l = 0; l < Lm(m); ++l)
                    for (int64_t i = 0; i < n; ++i)
                        B[static_cast<size_t>(Om(m) + l) * static_cast<size_t>(G) + static_cast<size_t>(clus[i])] += wt(i) * zv(m, l, i) * em[i];
            }
            r.n_clust = G;
            *rowsOut = G;
        } else if (type == 1) {
            // sigma (M x M, weighted mean cross-products of the residuals) = C C'
            std::vector<double> sig(static_cast<size_t>(M) * static_cast<size_t>(M));
            for (int a = 0; a < M; ++a)
                for (int c = 0; c < M; ++c) {
                    const double* ea = e.data() + static_cast<size_t>(a) * nz;
                    const double* ec = e.data() + static_cast<size_t>(c) * nz;
                    for (int64_t i = 0; i < n; ++i) tmp[static_cast<size_t>(i)] = wt(i) * ea[i];
                    sig[static_cast<size_t>(a) * static_cast<size_t>(M) + static_cast<size_t>(c)] = la::dot(tmp.data(), ec, n) / Nw;
                }
            std::vector<double> C(static_cast<size_t>(M) * static_cast<size_t>(M), 0.0);  // lower Cholesky
            for (int a = 0; a < M; ++a)
                for (int c = 0; c <= a; ++c) {
                    double s = sig[static_cast<size_t>(a) * static_cast<size_t>(M) + static_cast<size_t>(c)];
                    for (int t = 0; t < c; ++t) s -= C[static_cast<size_t>(a) * static_cast<size_t>(M) + static_cast<size_t>(t)] * C[static_cast<size_t>(c) * static_cast<size_t>(M) + static_cast<size_t>(t)];
                    C[static_cast<size_t>(a) * static_cast<size_t>(M) + static_cast<size_t>(c)] =
                        a == c ? std::sqrt(std::max(0.0, s)) : (C[static_cast<size_t>(c) * static_cast<size_t>(M) + static_cast<size_t>(c)] > 0 ? s / C[static_cast<size_t>(c) * static_cast<size_t>(M) + static_cast<size_t>(c)] : 0.0);
                }
            const int64_t rows = n * M;
            B.assign(static_cast<size_t>(rows) * Lz, 0.0);
            for (int p = 0; p < M; ++p)
                for (int m = p; m < M; ++m) {
                    const double cmp = C[static_cast<size_t>(m) * static_cast<size_t>(M) + static_cast<size_t>(p)];
                    for (int l = 0; l < Lm(m); ++l)
                        for (int64_t i = 0; i < n; ++i)
                            B[static_cast<size_t>(Om(m) + l) * static_cast<size_t>(rows) + static_cast<size_t>(p) * nz + static_cast<size_t>(i)] =
                                std::sqrt(wt(i)) * cmp * zv(m, l, i);
                }
            *rowsOut = rows;
        } else {  // 3 / 4: initial unadjusted, full or block-diagonal across equations
            const bool indep = type == 4;
            const int64_t rows = indep ? n * M : n;
            B.assign(static_cast<size_t>(rows) * Lz, 0.0);
            for (int m = 0; m < M; ++m)
                for (int l = 0; l < Lm(m); ++l)
                    for (int64_t i = 0; i < n; ++i)
                        B[static_cast<size_t>(Om(m) + l) * static_cast<size_t>(rows) + (indep ? static_cast<size_t>(m) * nz : 0) + static_cast<size_t>(i)] =
                            std::sqrt(wt(i)) * zv(m, l, i);
            *rowsOut = rows;
        }
        for (double& v : B) v /= sqN;
        return B;
    };
    // S = B'B (compensated), for e(S)
    auto gram = [&](const std::vector<double>& B, int64_t rows) {
        std::vector<double> S(Lz * Lz);
        for (size_t a = 0; a < Lz; ++a)
            for (size_t c = a; c < Lz; ++c) {
                const double v = la::dot(B.data() + a * static_cast<size_t>(rows), B.data() + c * static_cast<size_t>(rows), rows);
                S[a * Lz + c] = S[c * Lz + a] = v;
            }
        return S;
    };
    // R^-1 (upper, row-major) of an S given by its rows; W = Ri Ri'
    auto sqrt_inv = [&](const std::vector<double>& B, int64_t rows, std::vector<double>* Ri) {
        const std::vector<double> R = householder_r(B, rows, L, 0, nullptr);
        return upper_inverse(R, L, Ri);
    };
    auto w_of = [&](const std::vector<double>& Ri) {
        std::vector<double> W(Lz * Lz, 0.0);
        for (size_t a = 0; a < Lz; ++a)
            for (size_t c = 0; c < Lz; ++c) {
                double s = 0;
                for (size_t t = std::max(a, c); t < Lz; ++t) s += Ri[a * Lz + t] * Ri[c * Lz + t];
                W[a * Lz + c] = s;
            }
        return W;
    };
    // whitened system: C = Ri' G (L x k), d = Ri' g
    std::vector<double> G;
    auto whiten = [&](const std::vector<double>& Ri, const std::vector<double>& v, size_t cols) {
        // out (L x cols, col-major) = Ri' v, v L x cols col-major
        std::vector<double> out(Lz * cols, 0.0);
        for (size_t c = 0; c < cols; ++c)
            for (size_t a = 0; a < Lz; ++a) {
                double s = 0;
                for (size_t t = 0; t <= a; ++t) s += Ri[t * Lz + a] * v[c * Lz + t];
                out[c * Lz + a] = s;
            }
        return out;
    };
    auto crit = [&](const std::vector<double>& Ri) {
        const std::vector<double> d = whiten(Ri, gm, 1);
        double q = 0;
        for (double x : d) q += x * x;
        return q;
    };
    // least-squares GN step: argmin || C delta + d ||
    auto ls_step = [&](const std::vector<double>& Ri, std::vector<double>* delta) -> bool {
        std::vector<double> CD = whiten(Ri, G, kz);
        const std::vector<double> d = whiten(Ri, gm, 1);
        CD.insert(CD.end(), d.begin(), d.end());
        std::vector<double> qtd;
        const std::vector<double> Rc = householder_r(CD, L, k, 1, &qtd);
        std::vector<double> Rci;
        if (!upper_inverse(Rc, k, &Rci)) return false;
        delta->assign(kz, 0.0);
        for (size_t a = 0; a < kz; ++a) {
            double s = 0;
            for (size_t t = a; t < kz; ++t) s += Rci[a * kz + t] * qtd[t];
            (*delta)[a] = -s;
        }
        return all_finite(*delta);
    };
    auto fit = [&](const std::vector<double>& Ri, std::vector<double>& b) -> bool {
        residuals(b);
        moments();
        double q = crit(Ri);
        if (!std::isfinite(q)) {
            r.err = "gmm: the moment conditions are not finite at the initial values";
            r.err_code = "bad_input";
            return false;
        }
        r.iters.push_back({q, false});
        std::vector<double> delta, btry(kz);
        bool conv = false;
        for (int it = 0; it < kMaxIter; ++it) {
            build_G(b, &G);
            if (!ls_step(Ri, &delta)) {
                r.err = "gmm: singular G'WG (the moment conditions do not identify the parameters)";
                r.err_code = "not_identified";
                return false;
            }
            double scale = 1.0, q_new = q;
            bool improved = false, backed_up = false;
            for (int h = 0; h <= kMaxHalve; ++h) {
                for (size_t j = 0; j < kz; ++j) btry[j] = b[j] + scale * delta[j];
                residuals(btry);
                moments();
                q_new = crit(Ri);
                if (std::isfinite(q_new) && q_new < q) { improved = true; break; }
                scale *= 0.5;
                backed_up = true;
            }
            if (!improved) { conv = true; break; }
            b = btry;
            const double prev = q;
            q = q_new;
            r.iters.push_back({q, backed_up});
            if (std::fabs(prev - q) <= kTolObj * (std::fabs(prev) + 1.0)) { conv = true; break; }
        }
        // Refinement: full steps while the criterion does not rise beyond rounding,
        // until the step itself vanishes (the criterion stops resolving b first).
        for (int it = 0; conv && it < 8; ++it) {
            residuals(b);
            moments();
            build_G(b, &G);
            if (!ls_step(Ri, &delta)) break;
            double step = 0;
            for (size_t j = 0; j < kz; ++j) step = std::max(step, std::fabs(delta[j]) / (std::fabs(b[j]) + 1.0));
            if (!(step > 4 * std::numeric_limits<double>::epsilon())) break;
            for (size_t j = 0; j < kz; ++j) btry[j] = b[j] + delta[j];
            residuals(btry);
            moments();
            const double q_new = crit(Ri);
            if (!(std::isfinite(q_new) && q_new <= q * (1 + 64 * std::numeric_limits<double>::epsilon()) + 1e-300)) break;
            b = btry;
            q = q_new;
            if (step < 1e-14) break;
        }
        residuals(b);
        moments();
        r.converged = conv;
        return true;
    };

    // initial weight matrix
    std::vector<double> Ri(Lz * Lz, 0.0);
    int64_t rows = 0;
    if (sp.winit == 1) {
        for (size_t a = 0; a < Lz; ++a) Ri[a * Lz + a] = 1.0;
    } else {
        const std::vector<double> B0 = build_B(sp.winit_independent ? 4 : 3, nullptr, &rows);
        if (!sqrt_inv(B0, rows, &Ri)) {
            r.err = "initial weight matrix is not positive definite; check your instruments() "
                    "specification or try another winitial() option";
            r.err_code = "not_pd";
            return r;
        }
    }
    std::vector<double> W = w_of(Ri);

    std::vector<double> b = sp.b0, Rnew;
    if (!fit(Ri, b)) return r;
    r.ic = 1;
    if (sp.estimator >= 1) {
        const int maxUpd = sp.estimator == 1 ? 1 : sp.igmm_iterate;
        for (int u = 0; u < maxUpd; ++u) {
            const std::vector<double> Bw = build_B(sp.wmatrix, sp.wclus, &rows);
            if (!sqrt_inv(Bw, rows, &Rnew)) {
                r.err = "gmm: the weight matrix is not positive definite";
                r.err_code = "not_pd";
                return r;
            }
            const std::vector<double> Wnew = w_of(Rnew);
            const std::vector<double> bprev = b;
            const double dW = mreldif(Wnew, W);
            Ri = Rnew;
            W = Wnew;
            if (!fit(Ri, b)) return r;
            ++r.ic;
            if (sp.estimator == 2 && (dW < sp.igmm_weps || mreldif(b, bprev) < sp.igmm_eps)) break;
        }
    }

    // inference at the optimum. With C = R^-T G = Qc Rc (thin QR),
    //   (G'WG)^-1 = Rc^-1 Rc^-T  and  W G (G'WG)^-1 = R^-1 Qc Rc^-T,
    // so V = Rc^-1 (Bv R^-1 Qc)'(Bv R^-1 Qc) Rc^-T / N: the ill-conditioned
    // bread is never formed and multiplied back (winitial(identity) on raw
    // scales puts cond(G'G) near 1e15).
    build_G(b, &G);
    std::vector<double> CI = whiten(Ri, G, kz);
    for (size_t a = 0; a < Lz; ++a)
        for (size_t c = 0; c < Lz; ++c) CI.push_back(a == c ? 1.0 : 0.0);  // [C | I]: I column-major
    std::vector<double> qt;  // k x L row-major: Qc'
    const std::vector<double> Rc = householder_r(CI, L, k, L, &qt);
    std::vector<double> Rci;
    if (!upper_inverse(Rc, k, &Rci)) {
        r.err = "gmm: G'WG is singular at the converged parameters";
        r.err_code = "not_identified";
        return r;
    }
    std::vector<double> Ainv(kz * kz, 0.0);  // (G'WG)^-1 = Rc^-1 Rc^-T
    for (size_t a = 0; a < kz; ++a)
        for (size_t c = 0; c < kz; ++c) {
            double s = 0;
            for (size_t t = std::max(a, c); t < kz; ++t) s += Rci[a * kz + t] * Rci[c * kz + t];
            Ainv[a * kz + c] = s;
        }
    r.Qcrit = crit(Ri);
    if (sp.estimator == 0) {
        // one-step: e(Q) and e(J) are the criterion under the unadjusted weight
        // matrix at the estimates, (sigma2 Z'Z/N)^-1 (bank 582506f3: Q .15113963306522,
        // where the robust S^-1 would give the step-2 start value .13935043).
        std::vector<double> Ru;
        const std::vector<double> Bu = build_B(1, nullptr, &rows);
        r.Q = sqrt_inv(Bu, rows, &Ru) ? crit(Ru) : r.Qcrit;
    } else {
        r.Q = r.Qcrit;
    }
    r.J = Nw * r.Q;
    const std::vector<double> Bv = build_B(sp.vce, sp.vclus, &rows);
    std::vector<double> P(Lz * kz, 0.0);  // col-major L x k: R^-1 Qc
    for (size_t j = 0; j < kz; ++j)
        for (size_t a = 0; a < Lz; ++a) {
            double s = 0;
            for (size_t t = a; t < Lz; ++t) s += Ri[a * Lz + t] * qt[j * Lz + t];
            P[j * Lz + a] = s;
        }
    std::vector<double> BT(static_cast<size_t>(rows) * kz, 0.0);  // rows x k
    for (size_t j = 0; j < kz; ++j)
        for (size_t a = 0; a < Lz; ++a) {
            const double t = P[j * Lz + a];
            if (t == 0) continue;
            const double* bc = Bv.data() + a * static_cast<size_t>(rows);
            double* oc = BT.data() + j * static_cast<size_t>(rows);
            for (int64_t i = 0; i < rows; ++i) oc[i] += t * bc[i];
        }
    std::vector<double> mid(kz * kz);
    for (size_t a = 0; a < kz; ++a)
        for (size_t c = a; c < kz; ++c)
            mid[a * kz + c] = mid[c * kz + a] =
                la::dot(BT.data() + a * static_cast<size_t>(rows), BT.data() + c * static_cast<size_t>(rows), rows);
    r.V.assign(kz * kz, 0.0);
    for (size_t a = 0; a < kz; ++a)
        for (size_t c = 0; c < kz; ++c) {
            double s = 0;
            for (size_t t = a; t < kz; ++t)
                for (size_t u = c; u < kz; ++u) s += Rci[a * kz + t] * mid[t * kz + u] * Rci[c * kz + u];
            r.V[a * kz + c] = s / Nw;
        }
    for (size_t a = 0; a < kz; ++a)
        for (size_t c = a + 1; c < kz; ++c) r.V[a * kz + c] = r.V[c * kz + a] = 0.5 * (r.V[a * kz + c] + r.V[c * kz + a]);
    r.Vmb = Ainv;
    for (double& v : r.Vmb) v /= Nw;
    r.beta = b;
    r.S = gram(Bv, rows);
    r.W = W;
    r.G = G;
    r.ok = true;
    return r;
}

}  // namespace cecon
