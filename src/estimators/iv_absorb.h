// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// cecon — Stata `ivregress 2sls ..., absorb(varlist)`: the absorbed categorical
// variables are projected out of the depvar, every regressor and every instrument,
// and each variable's estimation-sample mean is then added back (a "mean shift"), so
// the 2SLS fit that follows keeps its intercept. The slopes equal the within fit's;
// the intercept is ybar - xbar'b, the residuals are the within residuals, and every
// variance (iid, robust, one-way cluster) is the plain 2SLS one on the shifted
// columns. The small-sample degrees of freedom are N - rank - df_a, where df_a is one
// fewer than the levels of each absorbed variable, summed with no allowance for
// levels shared between the variables (Stata's default). Under `dfabsorb` with two
// absorbed categorical variables the second's df is its levels less the connected
// components of their level graph (more than two: refused, see absorbed_dof). Weights
// ([aw] [pw] [fw] [iw]) project with weighted group means and add back each variable's
// weighted mean.
// Slope terms (`cat#c.x`, `c.x`; IvAbsorbSlope) are projected exactly with the factors
// (cyclic projections over the blocks when there are several). With no categorical term
// absorbed, Stata's absorb code absorbs the constant with the slope terms, so every
// column is projected on [slope terms, constant] and its mean added back as above: the
// slopes are those of the regression with ibn.cat#c.x and a constant included, and _cons
// is ybar - xbar'b. A slope term's df is the levels of its factor part (a bare `c.x`:
// one), with or without `dfabsorb`.
// Before the projection, ivregress's own collinearity check (an exogenous regressor in
// the span of the instrumented and earlier exogenous ones, an instrument in that of the
// earlier instruments or of the regressors) and its identification check, r(481), run
// on the variables as given. After the projection a regressor or instrument in the span
// of the absorbed terms and the constant, or collinear with its block's earlier columns
// once projected, is omitted (md.absorb_omitted), as Stata's ivregress omits it "because
// of collinearity with the absorb variable(s)".
#pragma once
#include <string>
#include <vector>

#include "core/model.h"
#include "estimators/iv2sls.h"

namespace cecon {

// While one of these is alive on the thread with on == true, run_iv applies the mean
// shift to the model it builds (cmd_iv's --fe-meanshift). It carries the request from
// the command line to the fit without changing run_iv's parameter list.
struct IvAbsorbMeanshiftScope {
    explicit IvAbsorbMeanshiftScope(bool on);
    ~IvAbsorbMeanshiftScope();
    IvAbsorbMeanshiftScope(const IvAbsorbMeanshiftScope&) = delete;
    IvAbsorbMeanshiftScope& operator=(const IvAbsorbMeanshiftScope&) = delete;
    bool prev;
};
bool iv_absorb_meanshift_active();

// ivregress gmm's own settings (cmd_iv --gmm-iterate/--gmm-eps/--gmm-weps and
// --gmm-ivregress-homo), carried to run_iv the same way: `igmm` (iterate > 0) and
// wmatrix(unadjusted)'s demeaned-residual variance. run_iv copies them onto the model.
struct IvGmmSettings {
    int iterate = 0;
    double eps = 1e-6, weps = 1e-6;
    bool ivregress_homo = false;
    // ivregress `perfect` (cmd_iv --inst-collin-perfect): the excluded instruments are
    // checked against [exog constant] only (IvModelData::inst_collin_perfect).
    bool inst_collin_perfect = false;
    // vce(hac bartlett L) for the 2SLS fit (cmd_iv --hac-lag L --hac-time T
    // [--hac-delta D]); hac_lag < 0 = none. See iv_hac_bartlett.
    int hac_lag = -1;
    std::string hac_time;
    double hac_delta = 1.0;
    // absorb() with `dfabsorb` (cmd_iv --fe-dfabsorb): the absorbed degrees of freedom
    // net of the levels the absorbed variables share (iv_absorb_meanshift).
    bool absorb_dfabsorb = false;
    // ivregress gmm's cluster weight matrix (cmd_iv --gmm-cluster-count): fewer clusters
    // than [exog constant instruments] cannot give a full-rank weight matrix and is
    // refused (IvModelData::gmm_cluster_count_check).
    bool gmm_cluster_count = false;
    // The base levels of factor regressors and instruments (cmd_iv --gmm-cluster-base),
    // which Stata's count includes though they are no columns of the fit.
    int gmm_cluster_base = 0;
};
struct IvGmmScope {
    explicit IvGmmScope(const IvGmmSettings& s);
    ~IvGmmScope();
    IvGmmScope(const IvGmmScope&) = delete;
    IvGmmScope& operator=(const IvGmmScope&) = delete;
    IvGmmSettings prev;
};
const IvGmmSettings& iv_gmm_settings();

// Applies the projection and mean shift to md in place: y, Xexog, Xendog and Zinst
// are demeaned by md.fe with their sample means added back, an intercept column is
// put first in Xexog, md.fe moves to md.fe_meanshifted (the fit then sees a plain
// model with a constant) and md.dof_absorbed / md.dof_absorbed_each are set (see
// above). md.weights, when present, weight the projection and the means.
void iv_absorb_meanshift(IvModelData& md);

// ivregress 2sls vce(hac bartlett|nwest L): the 2SLS fit's variance replaced by the
// Newey-West sandwich (Xhat'Xhat)^-1 Omega (Xhat'Xhat)^-1, scores s_i = xhat_i e_i,
// Omega = sum s_i s_i' + sum_{j=1..L} (1 - j/(L+1)) sum_{t_i - t_k = j}
// (s_i s_k' + s_k s_i'), a pair taken when the rows' times differ by exactly j time
// steps (gaps leave no pair); no small-sample factor. time is each md row's time
// value, delta the tsset step. The fit's se and model chi2 follow. Unweighted, no
// absorbed effects, 2SLS only (the caller refuses the rest).
void iv_hac_bartlett(const IvModelData& md, IvResult& r, const std::vector<double>& time,
                     double delta, int lag);

}  // namespace cecon
