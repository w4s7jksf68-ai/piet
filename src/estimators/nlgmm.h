// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// cecon — `nl` (nonlinear least squares) and `gmm` (single-equation nonlinear
// GMM), the P7 nonlinear pair.
//
// Both verbs are driven by a USER EXPRESSION compiled through the shared
// evaluator (src/core/expr_eval.h); the command layer turns that expression into
// the one thing this header needs — a residual e_i(b) for row i at parameter
// vector b — and everything below is estimator mathematics with no parsing in
// it. Keeping the callback at that boundary is what lets `nl` and `gmm` share a
// Jacobian routine, a line search and a convergence rule instead of two.
//
// Every formula here is pinned against StataBE 19.5 on the P7 pangram wave
// (internal capture p7_stata.log, lines 833-886); the
// assertions live in tests/unit/test_nlgmm.cpp.
#pragma once
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

namespace cecon {

// Residual for row `i` at parameter vector `b`. Both verbs supply one:
//   nl   e_i(b) = y_i - f(x_i; b)      (f is the right side of the `=` split)
//   gmm  e_i(b) = the user's expression, written as a residual
using NlResidFn = std::function<double(const std::vector<double>& b, int64_t i)>;

// The residual with its EXACT derivative (nl's polish, NlFitOptions::resid_grad):
// returns r_i(b) and writes d r_i / d b_j to grad[0 .. k) and to *mag the size of
// the terms r_i is the difference of (|y_i| + |f_i| for r = y - f), unweighted.
using NlResidGradFn = std::function<double(const std::vector<double>& b, int64_t i, double* grad, double* mag)>;

// One line of the iteration log. `backed_up` reproduces Stata's "(backed up)"
// annotation: the full Gauss-Newton step did not improve the objective and the
// step had to be shortened. The iteration COUNT is deliberately not a parity
// target — our line search is our own; only the converged numbers are pinned.
struct NlIter {
    double obj = 0;         // nl: residual SS.  gmm: the GMM criterion Q(b).
    bool backed_up = false;
    bool not_concave = false;  // nl_fit_stata: the normal matrix dropped a column
};

// ---------------------------------------------------------------------------
// Shared numeric Jacobian
// ---------------------------------------------------------------------------

// J[j*n + i] = d e_i / d b_j by CENTRAL differences with step
//     h_j = cbrt(DBL_EPSILON) * max(|b_j|, 1)
// (~6.06e-6 * scale), the step that balances the O(h^2) truncation error of a
// central difference against the O(eps/h) cancellation error. Stata's `nl` uses
// forward differences internally; central is used here because it is the safer
// choice for a hand-rolled Gauss-Newton, and the converged (J'J)^-1 it produces
// matches Stata's reported SEs well past the wave's 1e-5 relative tolerance
// (measured: worst leg 3e-7 relative — tests/unit/test_nlgmm.cpp).
//
// The divisor is the REALIZED step (b_j+h) - (b_j-h) as stored, not the nominal
// 2h: those differ by a rounding when b_j is far from 0, and using the nominal
// step puts that rounding straight into every Jacobian entry.
void nl_jacobian(const NlResidFn& resid, const std::vector<double>& b, int64_t n, int k,
                 std::vector<double>* J);

// ---------------------------------------------------------------------------
// nl — nonlinear least squares
// ---------------------------------------------------------------------------

struct NlResult {
    std::vector<std::string> names;  // parameter names, in first-appearance order
    std::vector<double> beta, se;
    std::vector<double> vcov;  // k*k, column-major

    int64_t n = 0;
    int k = 0;

    // Stata's ANOVA block. `df_m`/`df_t` follow the constant-term convention:
    // with a constant the total is CENTRED (df_t = n-1, df_m = k-1); without
    // one it is uncentred (df_t = n, df_m = k).
    double rss = 0, tss = 0, mss = 0;
    double df_r = 0, df_m = 0, df_t = 0;
    double r2 = 0, r2_adj = 0, rmse = 0;
    double sigma2 = 0;  // rss / df_r — the multiplier on (J'J)^-1
    double res_dev = 0;  // Stata "Res. dev." = n(1 + ln 2pi + ln(rss/n)), i.e. -2 lnL

    // Index of the parameter whose derivative column is CONSTANT — Stata's
    // "Parameter b0 is used as a constant term during estimation." -1 when the
    // model has no such parameter, in which case tss above is UNCENTRED.
    int cons_param = -1;

    std::vector<NlIter> iters;
    bool converged = false, ok = false;
    std::string err;

    // nl_fit_stata only (zero / empty from nl_fit's legacy path):
    int ic = 0;                // iterations as Stata's convergence rule counts them
    int rank = 0;              // rank of (J'WJ) at the optimum
    double nobs = 0;           // the N of the degrees of freedom (sum of fw/iw weights)
    int64_t n_clust = 0;       // vce(cluster): the number of clusters
    std::vector<double> vcov_mb;  // (J'W0J)^-1 under robust/cluster/hc: Stata's e(V_modelbased)
    std::vector<double> jac;   // d e_i / d b_j at the optimum, col-major n*k, unweighted
    std::vector<double> resid; // e_i at the optimum, unweighted
    int err_rc = 0;            // with err: Stata's return code for it (0: none)
    // Stage 2 (polish; NaN when it did not run): the distance estimate est it is
    // judged on (nlgmm.cpp nl_polish), the scaled Gauss-Newton step s left
    // at the answer and the path's contraction ratio rho; and whether it was
    // left unresolved (NlFitOptions::kPolishResolved).
    double polish_size = std::numeric_limits<double>::quiet_NaN();
    double polish_s = std::numeric_limits<double>::quiet_NaN();
    double polish_rho = std::numeric_limits<double>::quiet_NaN();
    int polish_steps = 0, polish_path_steps = 0;  // steps accepted: in the run, on the path to the answer
    // The Hessian certificate and Newton phase (nlgmm.cpp nl_newton; every
    // exact-derivative fit that is not perfect): whether it ran, the Newton steps
    // accepted (0: certified, or not, at the Gauss-Newton answer), the answer's
    // scaled Newton step (infinite when no point had a positive definite Hessian;
    // NaN when it did not run), and whether that Hessian was positive definite
    // undamped. It then decides resolution.
    bool newton_ran = false;
    int newton_steps = 0;
    double newton_s = std::numeric_limits<double>::quiet_NaN();
    bool newton_pd = false;
    bool polish_unresolved = false;
};

// Stata's `nl` (nl.ado + its Gauss-Newton in moptimize), as nl_fit_stata runs it.
//
//   Criterion: the optimizer maximizes V(b) = -sum w_i r_i(b)^2, r the residual
//     (under lnlsq(k) gm (ln(y - k) - ln(f - k))); its gradient is taken as
//     g = -J'W r and its curvature as A = J'W J (Gauss-Newton).
//   Derivatives: central differences with the step
//       h_j = (|b_j| + c) c, rounded to single precision, divided by 2 h_j,
//     c = epsilon() (default kStataEpsilon; Stata posts it as e(epsilon)).
//   Stage 1, Stata's iteration: the directions A^- g in the general optimizer's
//     step shell (logit.h ml_newton_path, step_forward and stata_invsym): an
//     improving step is run on by 1/8, 1/4, ... of itself while V rises; a
//     losing one is halved up to 60 times, else not taken; a point whose inverse
//     drops a column that A itself does not have as zero takes the loaded-
//     diagonal step. Stop: (mreldif(b, b_prev) <= tolerance or reldif(V, V_prev)
//     <= ltolerance) and the point usable and g A^- g' < nrtolerance (unless
//     ignore_nrtol). e(ic) counts its iterations; not met within maxiter:
//     converged = false at the last iterate.
//   Stage 2, only when `polish` and stage 1 converged (user ruling R2,
//     2026-11-25: e(ic) and e(converged) are Stata's, the estimate the converged
//     one): damped Gauss-Newton on the exact derivative to the least-squares
//     minimum, judged by the scaled Gauss-Newton step s extrapolated with the
//     path's contraction ratio rho, s/(1 - rho), or by a residual SS within its
//     evaluation noise (nlgmm.cpp nl_polish). A minimum it cannot resolve to
//     kPolishResolved leaves
//     e(converged) / e(ic) as Stata's and posts the polish's best point, or
//     Stata's stopping point if that has the smaller residual SS
//     (polish_unresolved; the caller notes it). The covariance is built
//     on Stata's step at the estimate either way.
//   Constant term (nl.ado): noconstant -> none; hasconstant(j) -> j; a linear
//     form's _cons; otherwise the parameter whose derivative column has the
//     smallest sd among those with sd < tolerance (|mean| + 1e-3).
struct NlFitOptions {
    // Mata's epsilon(1)^(1/3) (exp(ln(2^-52) / 3), one bit off cbrt(2^-52)):
    // Stata's derivative constant, e(epsilon) of every bank cell.
    static constexpr double kStataEpsilon = 0x1.965fea53d6e47p-18;
    double epsilon = kStataEpsilon;   // epsilon() / delta()
    double tolerance = 1e-6;          // tolerance() / eps()
    double ltolerance = 1e-7;         // ltolerance()
    double nrtolerance = 1e-5;        // nrtolerance()
    bool ignore_nrtol = false;        // nonrtolerance
    bool polish = true;               // stage 2 (callers pass it explicitly)
    // The residual's exact derivative for stage 2; empty: a finite difference
    // (a model whose expression has none here: float() of a parameter).
    NlResidGradFn resid_grad;
    // Stage 2 resolves the minimum when the scaled Newton step at a positive
    // definite Hessian (exact derivative: nlgmm.cpp nl_newton) or the distance
    // estimate est (finite-difference fallback: nl_polish) is at most this share
    // of each parameter; else polish_unresolved (unless the SS is within its
    // evaluation noise).
    static constexpr double kPolishResolved = 1e-7;
    // Objective weights per row: aweight/pweight normalized to mean 1, fweight /
    // iweight as given. `w0` weights the ANOVA sums as nl.ado's summarize does:
    // the raw aweight, the normalized pweight, the fweight / iweight.
    const double* w = nullptr;
    const double* w0 = nullptr;
    enum class WType { None, Aweight, Pweight, Fweight, Iweight } wtype = WType::None;
    int maxiter = 300;
    // gnr | robust | cluster | hc2 | hc3
    std::string vce = "gnr";
    const int64_t* cluster = nullptr;  // dense codes 0..G-1, when vce == cluster
    int noconstant = 0;                // 1: noconstant
    int hasconstant = -1;              // hasconstant(): the parameter's index
    int lf_cons = -1;                  // a linear form's _cons, by index
    double tss_scale = 1.0;            // lnlsq(): the TSS of ln(y-k) times gm^2
    // e(V_modelbased) = (J'WJ)^-1 times this: the mean raw weight's reciprocal
    // under aweight / pweight (the normalization undone), else 1.
    double mb_scale = 1.0;
};

// `y` is the dependent variable as the criterion sees it (ln(y-k) under lnlsq),
// for the total sum of squares; resid(b, i) the unweighted residual, which the
// fit weights by sqrt(w).
// The point nl_fit_stata posts when its polish could not resolve the minimum:
// true -- the polish's best -- unless its residual SS is above that of Stata's
// stopping point by more than the larger of the two points' evaluation noise N
// (an SS difference inside the noise decides nothing; the polish's point then has
// the smaller step); false -- Stata's stopping point -- also for any NaN
// (coordinator rulings 2026-11-27 and 2026-12-01, round 5).
bool nl_post_polished(double ssPolished, double noisePolished, double ssStata, double noiseStata);

NlResult nl_fit_stata(const NlResidFn& resid, const double* y, int64_t n,
                      const std::vector<double>& b0, const std::vector<std::string>& names,
                      const NlFitOptions& opt);

// `y` is the dependent variable on the estimation sample (length n) — needed
// only for the total sum of squares, since the residual callback already
// carries it. `b0` is the vector of {name=init} starting values.
//
// `w` (optional, length n; BUG-1283): Stata's aweight/pweight normalized to mean 1
// (nl.ado normalizes them to the observation count). The fit minimises sum w e^2,
// rss/tss/mss are the weighted sums (tss centred about the weighted mean), the
// constant-term test reads the unweighted derivative, and Res. dev. subtracts n times
// the mean log weight (nl.ado e(dev)). `robust` (Stata's pweight VCE): the sandwich
// (J'WJ)^-1 sum (w e J)(w e J)' (J'WJ)^-1 * n/(n-k) in place of sigma2 (J'WJ)^-1.
// StataBE `nl (y = {b0} + {b1}*x1 + {b2}*x2) [aw=w]` / `[pw=w]` on probe BUG-1283.do.
NlResult nl_fit(const NlResidFn& resid, const double* y, int64_t n, const std::vector<double>& b0,
                const std::vector<std::string>& names, const double* w = nullptr,
                bool robust = false);

// ---------------------------------------------------------------------------
// gmm — single-equation GMM, one-step, unadjusted initial weight matrix
// ---------------------------------------------------------------------------

struct GmmResult {
    std::vector<std::string> names;
    std::vector<double> beta, se;
    std::vector<double> vcov;  // k*k, column-major

    int64_t n = 0;
    int k = 0;        // parameters
    int n_moments = 0;  // instrument columns
    double q = 0;     // GMM criterion at the optimum

    std::vector<NlIter> iters;
    bool converged = false, ok = false;
    std::string err;
};

// Z is col-major n*L (the instrument matrix INCLUDING whatever constant column
// the caller decided to add). The estimator minimises
//
//     Q(b) = g(b)' W g(b),   g(b) = (1/N) Z'e(b),   W = (Z'Z/N)^-1
//
// — Stata's `winitial(unadjusted)`, which is what `onestep` leaves in place.
//
// VCE is Stata `gmm`'s DEFAULT, which is robust:
//
//     V = (1/N) (G'WG)^-1 G'W S W G (G'WG)^-1,   S = (1/N) sum_i e_i^2 z_i z_i'
//
// with G = (1/N) Z' de/db'. There is NO small-sample factor: the oracle pair
// (gmm's .0182848 for b0 against nl's iid .0183731 on the same sample) is what
// calibrates that, and an N/(N-1) factor would put the SE at .0182868 — five
// digits in, and outside the wave's 1e-5 relative tolerance. Measured, not
// assumed; tests/unit/test_nlgmm.cpp asserts the unfactored value.
GmmResult gmm_fit(const NlResidFn& resid, const double* Z, int64_t n, int n_moments,
                  const std::vector<double>& b0, const std::vector<std::string>& names);


// ---------------------------------------------------------------------------
// gmm (full) — Stata `gmm`'s interactive estimator: one or more residual
// equations, each with its own instrument list; the one-step, two-step (the
// default) and iterated estimators; the initial weight matrix (unadjusted,
// optionally block-diagonal across equations, or the identity); the weight
// matrix and the VCE of type robust, unadjusted or cluster; aweights/pweights
// (normalised to sum N, meat weighted by w^2) and fweights/iweights (N = sum w,
// meat weighted by w).
//
// Moments g(b) = (1/N) sum_i w_i h_i(b), h_i the stacked z_mi e_mi. Each step
// minimises Q(b) = g'Wg by Gauss-Newton from the previous step's estimates; the
// two-step W is S(b1)^-1, S the wmatrix() estimate on the step-1 residuals; the
// iterated estimator repeats until W (or b) moves by less than 1e-6 (mreldif).
// V = (G'WG)^-1 G'W S W G (G'WG)^-1 / N with S the vce() estimate on the final
// residuals; V_modelbased = (G'WG)^-1 / N. All verified against StataBE 19.5
// (vs-stata bank 6858022a default, 9aa98f1b cluster, 64d051fb igmm, d062f1f6 aw,
// 6b90790d fw) to the T3 tier.
// ---------------------------------------------------------------------------

using GmmEqResidFn = std::function<double(int eq, const std::vector<double>& b, int64_t i)>;

struct GmmExSpec {
    int M = 1;                          // equations
    std::vector<int> L;                 // instruments per equation (constant included)
    std::vector<const double*> Z;       // per equation, col-major n x L[m]
    GmmEqResidFn resid;
    int64_t n = 0;
    std::vector<double> b0;
    const double* w = nullptr;          // moment weights (aw/pw normalised to mean 1)
    const double* omega = nullptr;      // meat weights (w^2 for aw/pw, w for fw/iw)
    double Nw = 0;                      // N: n, or sum w for fw/iw
    int winit = 0;                      // 0 unadjusted, 1 identity
    bool winit_independent = false;     // block-diagonal across equations
    int estimator = 1;                  // 0 onestep, 1 twostep, 2 igmm
    int wmatrix = 0;                    // 0 robust, 1 unadjusted, 2 cluster
    const int64_t* wclus = nullptr;     // cluster codes 0..G-1 for wmatrix(cluster)
    int vce = 0;                        // 0 robust, 1 unadjusted, 2 cluster
    const int64_t* vclus = nullptr;
    double igmm_eps = 1e-6, igmm_weps = 1e-6;
    int igmm_iterate = 16000;
};

struct GmmExResult {
    std::vector<double> beta;
    std::vector<double> V, Vmb;         // k x k
    std::vector<double> S, W;           // L x L (S: the vce() estimate at the optimum)
    std::vector<double> G;              // L x k, col-major
    double Q = 0, Qcrit = 0, J = 0;
    int k = 0, Ltot = 0, ic = 0;
    int64_t n_clust = 0;
    bool converged = false, ok = false;
    std::string err, err_code;
    std::vector<NlIter> iters;
};

GmmExResult gmm_fit_ex(const GmmExSpec& spec);

}  // namespace cecon
