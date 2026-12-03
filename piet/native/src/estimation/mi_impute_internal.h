// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Multiple imputation: the numerical core of `mi impute pmm`, `logit`,
// `ologit`, `chained` and `mvn` (mi_impute_methods.cpp). Everything here works
// on the m=0 data held in memory: one entry per m=0 observation, in _mi_id
// order, NaN for a missing value. The methods are [MI] mi impute pmm / logit /
// ologit / chained / mvn, Methods and formulas:
//   * a univariate model is fitted to the observed values of the imputation
//     variable (OLS for regress and pmm; logit and ordered logit by maximum
//     likelihood), its parameters are drawn from their posterior (regress /
//     pmm: sigma*^2 = s^2 (n0-q)/chi2(n0-q), beta* ~ N(b, sigma*^2 (Z'Z)^-1);
//     logit / ologit: the large-sample normal N(b, V)), and the missing values
//     are drawn from the model at the drawn parameters (pmm: the observed value
//     of one of the knn complete observations whose linear prediction z'beta*
//     is closest, picked at random);
//   * chained imputes the variables from the most to the least observed; a
//     monotone missing-value pattern is imputed in one pass (each variable
//     conditional on the ones before it), otherwise the chain starts that way
//     and then runs `burnin` full-conditional cycles;
//   * mvn runs EM to the posterior mode (the start for data augmentation), then
//     data augmentation: an I step drawing every observation's missing values
//     from their conditional normal, a P step drawing Sigma from its inverted
//     Wishart posterior and Theta from N(Theta_ols, Sigma (x) (Z'Z)^-1).
// The random numbers come from the session's generator (Stata's mt64 stream,
// so r(rngstate) is the state they start from): uniforms are runiform();
// normals (the inverse normal CDF of runiform()) and chi-squares (a gamma
// squeeze on those) are PIET's own until Stata's rnormal()/rchi2() methods are
// identified (BUG-1060), so
// imputed VALUES are not Stata's; everything that does not depend on the
// draws (counts, the observed-data fits, EM) is.
#pragma once

#include <string>
#include <vector>

#include "core/rng_mt64.h"

namespace piet::handlers::mi::impute {

using Vec = std::vector<double>;
using Mat = std::vector<std::vector<double>>;

// Draws from the session generator.
class Draws {
 public:
  explicit Draws(cecon::Mt64& g) : g_(g) {}
  double uniform() { return g_.runiform(); }
  double normal();
  double chi2(double df);

 private:
  cecon::Mt64& g_;
};

// One univariate conditional model.
struct UvModel {
  std::string method;  // regress | pmm | logit | ologit
  int knn = 1;
  bool noconstant = false;
};

// A fitted univariate model. Coefficients are in the predictor order with the
// constant last (regress, pmm, logit); ologit's are the slopes then the
// K-1 cutpoints. Collinear predictors are dropped (coefficient 0).
struct UvFit {
  Vec beta;
  Mat V;            // logit / ologit: the inverse information
  Mat ZtZinv;       // regress / pmm: (Z'Z)^-1 (generalised)
  double s2 = 0;    // regress / pmm: RSS / (n0 - q)
  long long n0 = 0; // observations fitted
  int q = 0;        // estimated (non-dropped) coefficients
  std::vector<char> dropped;  // per predictor column (incl. the constant)
  Vec levels;       // ologit: the observed categories, ascending
  double ll = 0;    // logit / ologit: log likelihood at the estimate
  int iterations = 0;
};

// Columns of predictors for a model, each aligned with the m=0 rows.
using Columns = std::vector<const Vec*>;

// What logit's perfect-prediction screen needs beyond the design: the name of
// each predictor column (for its r(2000) message) and, for a categorical
// predictor entered as i.var, the indicator of its base level, which the
// screen tests at its place in the varlist (before the column `before`) but
// which never enters the fit -- as PIET's `logit ... i.var` screens it.
struct ScreenBase {
  size_t before = 0;
  Vec col;           // 1 where var == base level, 0 elsewhere, NaN where var is missing
  std::string name;  // <level>.var
};
struct ScreenInfo {
  std::vector<std::string> names;  // one per predictor column
  std::vector<ScreenBase> bases;
};

// Fit `m` to the rows `fit` (y observed and every predictor nonmissing).
// Returns false with *rc / *msg on failure. The checks are those mi impute
// makes after running the method's command on the observed data:
//   * logit applies the perfect-prediction screen of PIET's `logit` (the
//     rule of the engine's binary_perfect_screen, [R] logit Model
//     identification): an outcome a predictor separates completely is
//     logit's r(2000) "outcome = x > # predicts data perfectly", an outcome
//     that no longer varies once the perfect predictors are dropped is
//     r(2000), and a perfect predictor (an e(rules) row other than "omitted
//     because of collinearity") is mi impute's r(498);
//   * ologit: an observation whose own category the fitted model predicts
//     with probability 1 - 1e-6 or more (completely determined, e(N_cd) > 0)
//     is r(498);
//   * a fit that does not converge is r(430) "<cmd> failed to converge on
//     observed data".
// Also 2000 (no observations) and 2001 (insufficient observations).
bool fitModel(const UvModel& m, const Vec& y, const Columns& X, const std::vector<long long>& fit, UvFit* out,
              int* rc, std::string* msg, const ScreenInfo* screen = nullptr);
// Draw the parameters and impute the rows `miss`; `out` is aligned with miss.
bool imputeRows(const UvModel& m, const UvFit& f, const Vec& y, const Columns& X,
                const std::vector<long long>& fit, const std::vector<long long>& miss, Draws& dr, Vec* out,
                std::string* msg);

// ---- multivariate normal (mvn) -------------------------------------------

struct MvnSpec {
  bool noconstant = false;
  int burnin = 100, burnbetween = 100;
  std::string prior = "uniform";  // uniform | jeffreys | ridge
  double priorDf = 0;
  int emIterate = 100;
  double emTol = 1e-5;
  int nImpute = 0;  // imputations to produce (0: EM only)
};

struct MvnResult {
  // in the order of the imputation variables as given (ivars)
  Mat beta0Em, sigma0Em, betaEm, sigmaEm, betaL, sigmaL;
  Vec wlf;  // theta_last - theta_previous: vec(Theta) by variable, then vech(Sigma)
  int niter = 0;
  bool converged = false;
  double llobs = 0, lpobs = 0;
  long long nEm = 0, nEEm = 0, nMisEm = 0, nSEm = 0;
  Vec nPat;      // min, mean, max observations per pattern (EM sample)
  Vec nE;        // observations per pattern incl. the all-missing one
  std::vector<int> order;  // computation order (indices into ivars)
  long long omitted = 0;
  // imputed values: [imputation][variable] aligned with `rows`
  std::vector<long long> rows;  // sample rows with a missing imputation variable
  std::vector<std::vector<Vec>> values;
};

// X: the imputation variables; Z: complete predictors (no constant); sample:
// the imputation sample rows (Z nonmissing).
bool runMvn(const MvnSpec& spec, const std::vector<Vec>& X, const std::vector<Vec>& Z,
            const std::vector<long long>& sample, Draws& dr, MvnResult* out, int* rc, std::string* msg);

}  // namespace piet::handlers::mi::impute
