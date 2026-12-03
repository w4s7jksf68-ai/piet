// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "common.h"
#include "commands.h"

#include "core/collinear.h"
#include "estimators/ivml.h"
#include "estimators/logit.h"
#include "estimators/probit.h"
#include "estimators/tobit.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <optional>

// P7 wave — ivprobit, ivtobit (Stata's `ivprobit` / `ivtobit`, the full-information
// MLE forms, not the two-step ones).
//
// Both verbs are the same two-equation model with a different observation rule on
// the structural outcome, so they share run_ivml() below and differ only in the
// IvKind they pass, the censoring options they accept, and the extra sd(e.y) row
// ivtobit reports.
//
// VARLISTS. Stata writes `ivprobit y1 x (y2 = z)`; parsing that parenthesized form
// is PIET's job, so this CLI takes the three lists explicitly: --y, --x (structural
// exogenous), --endog (the endogenous regressor), --instruments (the excluded
// instruments). The two designs are then assembled as
//     Xs = [endog, x…, intercept]   (structural — Stata's coefficient table order)
//     Xw = [x…, instruments…, intercept]  (reduced form — the "Exogenous: x z" footer)
// from ONE load_glm pass over y + endog + instruments + x, so both equations and
// every reported statistic share a single listwise-deleted sample. That single pass
// is also why the two commands legitimately report different N on the same data —
// ivprobit never touches the tobit outcome, so its sample keeps rows the tobit run
// drops (4,800 vs 4,778 on the P7 wave fixture).
//
// A two-step (Newey / Amemiya) estimator would land close on the structural
// coefficients but has no corr(e.endog,e.y) or sd(e.·) rows at all, and no Wald
// test of exogeneity built from them — the oracle prints standard errors for those
// rows, which only full-information ML produces. estimators/ivml.h is the FIML.
// BUG-1500: ivprobit's `twostep` option asks for that two-step estimator by name;
// --twostep serves it (run_ivprobit_twostep), a different model, not a stand-in.

namespace cecon {
namespace cli {

// cmds_mle.cpp: compact_glm_rows, the rows a perfect-prediction rule leaves.
void glm_keep_rows(GlmInputs& g, const std::vector<char>& keep);
std::vector<BinaryBaseLevel> binary_base_levels(const Dataset& ds, const std::vector<std::string>& xs,
                                                const GlmInputs& g);
BinaryPerfectScreen binary_screen_with_bases(const double* X, int64_t n, int k, int ncheck,
                                             const double* y, const std::vector<BinaryBaseLevel>& bases);
std::string binary_rule_name(const BinaryPerfectRule& r, const std::vector<std::string>& names, bool stripe);

namespace {

enum class IvKind { Probit, Tobit };

// Index of `name` in `names`, or -1. Plain (non-factor) variables come back out of
// build_model under their own name, which is why --endog/--instruments are
// restricted to plain names below: the lookup is what pins each requested variable
// to its column no matter how the factor expansion of --x reshuffled the rest.
int find_name(const std::vector<std::string>& names, const std::string& name) {
    for (size_t i = 0; i < names.size(); ++i)
        if (names[i] == name) return static_cast<int>(i);
    return -1;
}

// ---- `ivprobit ..., twostep`: Newey's minimum chi-squared estimator ----
// BUG-1500. [R] ivprobit, Methods and formulas: every exogenous variable forms x, the
// structural regressors form z; alpha, the reduced-form probit's x coefficients, equals
// D delta with D = (Pi, I1) up to a known covariance Omega, and delta is the GLS solution
// of that system. Both probits are `probit` at its default maximize options with the
// covariance probit posts. The reply names coefficients without an equation, as e(b) does.

// Columns of the sample, gathered into one n x cols matrix.
std::vector<double> gather_columns(const std::vector<const double*>& columns, int64_t n) {
    std::vector<double> out;
    out.reserve(columns.size() * static_cast<size_t>(n));
    for (const double* c : columns) out.insert(out.end(), c, c + n);
    return out;
}

// Regressions on one fixed design. `fweights` (nullptr = none): row i stands for
// fweights[i] copies of itself, so x'x, x'y and the sums of squares count it that
// many times and the residual degrees of freedom are Sum w - k, as `regress` with
// [fweight=] has them (the same numbers as on the expanded data).
class FixedDesignOls {
public:
    FixedDesignOls(std::vector<double> design, int64_t n, int k, const double* fweights = nullptr)
        : design_(std::move(design)), n_(n), k_(k), inv_xx_(static_cast<size_t>(k) * static_cast<size_t>(k)),
          fweights_(fweights) {
        if (fweights_ == nullptr) {
            la::xtx(design_.data(), n_, k_, inv_xx_.data());
        } else {
            std::vector<double> scaled(design_);
            for (int c = 0; c < k_; ++c)
                for (int64_t i = 0; i < n_; ++i)
                    scaled[static_cast<size_t>(c) * static_cast<size_t>(n_) + static_cast<size_t>(i)] *=
                        std::sqrt(fweights_[i]);
            la::xtx(scaled.data(), n_, k_, inv_xx_.data());
        }
        invertible_ = la::spd_inverse(inv_xx_.data(), k_) == 0;
    }
    bool invertible() const { return invertible_; }

    std::vector<double> coefficients(const double* outcome) const {
        std::vector<double> xy(static_cast<size_t>(k_)), b(static_cast<size_t>(k_));
        if (fweights_ == nullptr) {
            la::xtv(design_.data(), n_, k_, outcome, xy.data());
        } else {
            std::vector<double> wy(outcome, outcome + n_);
            for (int64_t i = 0; i < n_; ++i) wy[static_cast<size_t>(i)] *= fweights_[i];
            la::xtv(design_.data(), n_, k_, wy.data(), xy.data());
        }
        la::matvec(inv_xx_.data(), k_, xy.data(), b.data());
        return b;
    }
    std::vector<double> residuals(const double* outcome, const std::vector<double>& b) const {
        std::vector<double> e(static_cast<size_t>(n_));
        la::residual(design_.data(), n_, k_, b.data(), outcome, e.data());
        return e;
    }
    // Sum w_i v_i^2 (w = 1 without fweights).
    double weighted_sumsq(const std::vector<double>& v) const {
        if (fweights_ == nullptr) return la::sumsq(v.data(), n_);
        double s = 0.0;
        for (int64_t i = 0; i < n_; ++i) s += fweights_[i] * v[static_cast<size_t>(i)] * v[static_cast<size_t>(i)];
        return s;
    }
    // The number of observations: Sum w under fweights, else the rows.
    double observations() const {
        if (fweights_ == nullptr) return static_cast<double>(n_);
        double s = 0.0;
        for (int64_t i = 0; i < n_; ++i) s += fweights_[i];
        return s;
    }
    // The conventional covariance s^2 (x'x)^-1 of the regression of `outcome`.
    std::vector<double> conventional_cov(const double* outcome) const {
        const std::vector<double> e = residuals(outcome, coefficients(outcome));
        const double s2 = weighted_sumsq(e) / (observations() - static_cast<double>(k_));
        std::vector<double> cov = inv_xx_;
        for (double& v : cov) v *= s2;
        return cov;
    }

private:
    std::vector<double> design_;
    int64_t n_;
    int k_;
    std::vector<double> inv_xx_;
    const double* fweights_ = nullptr;
    bool invertible_ = false;
};

struct TwostepProbit {
    std::vector<double> b, V;
};

// y on `design` (constant last); fweights as `probit [fweight=]` takes them (nullptr = none).
TwostepProbit twostep_probit(const std::vector<double>& design, int64_t n, int k, const double* y,
                             const double* fweights) {
    const ProbitResult fit = probit_fit_ml(design.data(), n, k, y, MlMaxOptions(), nullptr, true, fweights);
    if (!fit.converged || fit.separated_perfect)
        throw EngineError("no_convergence",
            "ivprobit, twostep: a probit step did not converge or predicts the outcome perfectly");
    return {fit.beta, probit_observed_info(fit, design.data(), n, k, y).bread};
}

// ivtobit's steps: the tobit of y on `design` (constant last) at the command's
// limits; V is the coefficients' block of its observed-information covariance.
// fweights: each row's log likelihood counted w_i times (nullptr = none).
TwostepProbit twostep_tobit(const std::vector<double>& design, int64_t n, int k, const double* y,
                            bool has_ll, double ll, bool has_ul, double ul, const double* fweights) {
    const TobitResult fit = tobit_fit(design.data(), n, k, y, has_ll, ll, has_ul, ul, fweights, nullptr);
    const size_t K = static_cast<size_t>(k);
    if (!fit.ok || !fit.converged || fit.beta.size() != K || fit.vcov.size() != (K + 1) * (K + 1))
        throw EngineError("no_convergence", "ivtobit, twostep: a tobit step did not converge");
    std::vector<double> V(K * K);
    for (size_t c = 0; c < K; ++c)
        for (size_t a = 0; a < K; ++a) V[c * K + a] = fit.vcov[c * (K + 1) + a];
    return {fit.beta, V};
}

// One step of the two-step estimator: the binary or censored fit of y on a design.
using TwostepStep = std::function<TwostepProbit(const std::vector<double>& design, int64_t n, int k)>;

// b' inverse(V[which, which]) b on the listed coefficients; false when not invertible.
bool wald_on(const std::vector<double>& b, const std::vector<double>& V, int k, const std::vector<int>& which,
             double& chi2) {
    const int m = static_cast<int>(which.size());
    const size_t K = static_cast<size_t>(k), M = static_cast<size_t>(m);
    std::vector<double> block(M * M), sub_b(M), solved(M);
    for (size_t a = 0; a < M; ++a) {
        sub_b[a] = b[static_cast<size_t>(which[a])];
        for (size_t c = 0; c < M; ++c)
            block[c * M + a] = V[static_cast<size_t>(which[c]) * K + static_cast<size_t>(which[a])];
    }
    if (la::spd_inverse(block.data(), m) != 0) return false;
    la::matvec(block.data(), m, sub_b.data(), solved.data());
    chi2 = 0.0;
    for (size_t a = 0; a < M; ++a) chi2 += sub_b[a] * solved[a];
    return true;
}

// A row of the coefficient table.
json twostep_coef_row(const std::string& name, double b, double se, double zc) {
    const bool has_se = se > 0.0;
    const double z = has_se ? b / se : 0.0;
    return {{"name", name}, {"b", b}, {"se", se}, {"z", z}, {"p", has_se ? z_twosided_pvalue(z) : 1.0},
            {"ci_lo", b - zc * se}, {"ci_hi", b + zc * se}};
}

// The two-step reply; the caller adds e(rules) / the censoring counts and
// e(sample), and emits it. ivtobit's two-step estimator ([R] ivtobit, Methods and
// formulas) is the same minimum chi-squared construction with tobit steps.
// fweights (nullptr = none): every step -- the first-stage regressions, both binary
// or censored steps (`step` carries them), the regression that completes Omega --
// counts row i w_i times, and e(N) and the completely-determined counts are sums of
// the weights; the estimator is the one of the expanded data.
json iv_twostep_reply(const char* cmd, const TwostepStep& step, const GlmInputs& g,
                      const std::vector<int>& ie, const std::vector<int>& iz,
                      const std::vector<int>& ix, int icons,
                      const std::vector<std::string>& endog,
                      const std::vector<std::string>& instr, bool level_set, double level,
                      double zc, bool emit_v, const double* fweights) {
    const int64_t n = g.n;
    const auto weight_of = [fweights](int64_t i) { return fweights == nullptr ? 1.0 : fweights[i]; };
    const bool binary = std::string(cmd) == "ivprobit";
    const int n_endog = static_cast<int>(ie.size()), n_incl = static_cast<int>(ix.size());
    const int n_instr = static_cast<int>(iz.size());
    const int kx = n_instr + n_incl + 1, ks = n_endog + n_incl + 1;
    const size_t KX = static_cast<size_t>(kx), KS = static_cast<size_t>(ks);
    const auto column = [&](int j) { return g.X.data() + static_cast<std::ptrdiff_t>(j) * n; };
    const auto columns_of = [&](const std::vector<int>& ids) {
        std::vector<const double*> out;
        for (int j : ids) out.push_back(column(j));
        return out;
    };
    const std::vector<const double*> endog_cols = columns_of(ie), incl_cols = columns_of(ix),
                                     instr_cols = columns_of(iz);
    const double* constant = column(icons);
    const auto concat = [](std::initializer_list<std::vector<const double*>> parts) {
        std::vector<const double*> out;
        for (const auto& part : parts) out.insert(out.end(), part.begin(), part.end());
        return out;
    };

    const FixedDesignOls on_x(gather_columns(concat({instr_cols, incl_cols, {constant}}), n), n, kx, fweights);
    const double n_obs = on_x.observations();
    if (!on_x.invertible())
        throw EngineError("bad_input", "ivprobit: the instruments and exogenous regressors are collinear");

    // First stages: D (kx x ks) holds Pi for the endogenous columns and picks the included
    // exogenous and the constant out of x for the others; the residuals move to the probits.
    std::vector<double> D(KX * KS, 0.0);
    std::vector<std::vector<double>> first_stage_resid;
    std::vector<const double*> resid_cols;
    // Each first stage as `regress` reports it (the `first` option prints them): the
    // coefficients in x's order (instruments, included exogenous, constant), their
    // conventional standard errors and the sums of squares.
    json first_stages = json::array();
    std::vector<std::string> x_names;
    for (int j : iz) x_names.push_back(g.names[static_cast<size_t>(j)]);
    for (int j : ix) x_names.push_back(g.names[static_cast<size_t>(j)]);
    x_names.push_back("_cons");
    for (int j = 0; j < n_endog; ++j) {
        const double* yj = endog_cols[static_cast<size_t>(j)];
        const std::vector<double> pi_j = on_x.coefficients(yj);
        std::copy(pi_j.begin(), pi_j.end(), D.begin() + static_cast<std::ptrdiff_t>(static_cast<size_t>(j) * KX));
        first_stage_resid.push_back(on_x.residuals(yj, pi_j));
        const std::vector<double> cov = on_x.conventional_cov(yj);
        double mean = 0.0;
        for (int64_t i = 0; i < n; ++i) mean += weight_of(i) * yj[i];
        mean /= n_obs;
        double tss = 0.0;
        for (int64_t i = 0; i < n; ++i) tss += weight_of(i) * (yj[i] - mean) * (yj[i] - mean);
        const double rss = on_x.weighted_sumsq(first_stage_resid.back());
        json se = json::array();
        for (size_t c = 0; c < KX; ++c) se.push_back(std::sqrt(std::max(0.0, cov[c * KX + c])));
        json stage = {{"depvar", endog[static_cast<size_t>(j)]}, {"names", x_names}, {"b", pi_j},
                      {"se", se}, {"n_obs", n}, {"df_m", kx - 1}, {"df_r", n - kx},
                      {"rss", rss}, {"tss", tss}};
        if (fweights != nullptr) {
            stage["n_obs"] = n_obs;
            stage["df_r"] = n_obs - static_cast<double>(kx);
        }
        first_stages.push_back(std::move(stage));
    }
    for (const auto& e : first_stage_resid) resid_cols.push_back(e.data());
    for (int t = 0; t <= n_incl; ++t)
        D[static_cast<size_t>(n_endog + t) * KX + static_cast<size_t>(n_instr + t)] = 1.0;

    // The reduced-form probit gives alpha (x's coefficients), lambda (the residuals')
    // and alpha's covariance, which starts Omega.
    const int k_rf = kx + n_endog;
    const TwostepProbit rf = step(gather_columns(concat({instr_cols, incl_cols, resid_cols, {constant}}), n), n, k_rf);
    const auto rf_position = [&](size_t x_pos) {  // x's constant sits past the residuals
        return x_pos + 1 == KX ? static_cast<size_t>(k_rf - 1) : x_pos;
    };
    std::vector<double> alpha(KX), omega(KX * KX);
    for (size_t a = 0; a < KX; ++a) {
        alpha[a] = rf.b[rf_position(a)];
        for (size_t c = 0; c < KX; ++c)
            omega[c * KX + a] = rf.V[rf_position(c) * static_cast<size_t>(k_rf) + rf_position(a)];
    }

    // The 2SIV probit gives the endogenous coefficients and the test of exogeneity.
    const int k_siv = n_endog + n_incl + n_endog + 1;
    const TwostepProbit siv = step(gather_columns(concat({endog_cols, incl_cols, resid_cols, {constant}}), n), n, k_siv);
    std::vector<int> resid_at;
    for (int j = 0; j < n_endog; ++j) resid_at.push_back(n_endog + n_incl + j);
    double chi2_exog = 0.0;
    if (!wald_on(siv.b, siv.V, k_siv, resid_at, chi2_exog))
        throw EngineError("no_convergence", "ivprobit, twostep: the test of exogeneity is not defined");

    // Omega's other term: the regression of sum_j y2_j (lambda_j - beta_j) on x.
    std::vector<double> mixed(static_cast<size_t>(n), 0.0);
    for (int j = 0; j < n_endog; ++j) {
        const double gap = rf.b[static_cast<size_t>(kx - 1 + j)] - siv.b[static_cast<size_t>(j)];
        const double* y2 = endog_cols[static_cast<size_t>(j)];
        for (int64_t i = 0; i < n; ++i) mixed[static_cast<size_t>(i)] += y2[i] * gap;
    }
    const std::vector<double> mixed_cov = on_x.conventional_cov(mixed.data());
    for (size_t i = 0; i < omega.size(); ++i) omega[i] += mixed_cov[i];

    // The GLS solution.
    if (la::spd_inverse(omega.data(), kx) != 0)
        throw EngineError("no_convergence", "ivprobit, twostep: Omega is not positive definite");
    std::vector<double> weighted_D(KX * KS), weighted_alpha(KX), V(KS * KS), normal_rhs(KS);
    for (size_t c = 0; c < KS; ++c) la::matvec(omega.data(), kx, D.data() + c * KX, weighted_D.data() + c * KX);
    la::matvec(omega.data(), kx, alpha.data(), weighted_alpha.data());
    for (size_t a = 0; a < KS; ++a) {
        const double* da = D.data() + a * KX;
        normal_rhs[a] = la::dot(da, weighted_alpha.data(), kx);
        for (size_t c = 0; c < KS; ++c) V[c * KS + a] = la::dot(da, weighted_D.data() + c * KX, kx);
    }
    if (la::spd_inverse(V.data(), ks) != 0)
        throw EngineError("no_convergence", "ivprobit, twostep: D' Omega^-1 D is not positive definite");
    std::vector<double> delta(KS);
    la::matvec(V.data(), ks, normal_rhs.data(), delta.data());

    // ---- the reply ----
    std::vector<std::string> names;
    for (int j : ie) names.push_back(g.names[static_cast<size_t>(j)]);
    for (int j : ix) names.push_back(g.names[static_cast<size_t>(j)]);
    names.push_back("_cons");
    json coefs = json::array();
    for (size_t c = 0; c < KS; ++c)
        coefs.push_back(twostep_coef_row(names[c], delta[c], std::sqrt(std::max(0.0, V[c * KS + c])), zc));

    const int df_model = ks - 1;
    std::vector<int> slope_at(static_cast<size_t>(df_model));
    for (int c = 0; c < df_model; ++c) slope_at[static_cast<size_t>(c)] = c;
    double chi2 = 0.0;  // stays 0 when the slopes' covariance has no inverse
    if (df_model > 0) wald_on(delta, V, ks, slope_at, chi2);

    // Rows the fitted structural index determines completely. The bound was bracketed
    // on StataBE (e(N_cds) between indices 17.92 and 18.21 on the BUG-1500 data).
    constexpr double kDeterminedIndex = 18.0;
    const std::vector<double> z_design = gather_columns(concat({endog_cols, incl_cols, {constant}}), n);
    std::vector<double> index(static_cast<size_t>(n));
    la::mat_vec(z_design.data(), n, ks, delta.data(), index.data());
    double n_cds = 0, n_cdf = 0;  // fweights: counted w_i times
    for (int64_t i = 0; i < n; ++i) {
        const double v = index[static_cast<size_t>(i)];
        if (v > kDeterminedIndex) n_cds += weight_of(i);
        if (v < -kDeterminedIndex) n_cdf += weight_of(i);
    }

    json exogenous = json::array();
    for (int j : ix) exogenous.push_back(g.names[static_cast<size_t>(j)]);
    for (int j : iz) exogenous.push_back(g.names[static_cast<size_t>(j)]);
    json n_obs_out = n;  // the rows; Sum w under fweights
    if (fweights != nullptr) n_obs_out = n_obs;
    json out = {{"estimator", cmd}, {"method", "twostep"}, {"vce", "twostep"},
                {"n_obs", n_obs_out}, {"n_dropped_missing", g.n_dropped}, {"coefs", coefs},
                {"endogenous", endog}, {"instruments", instr}, {"exogenous", exogenous},
                {"chi2", chi2}, {"df_chi2", df_model}, {"df_m", df_model},
                {"p_chi2", chi2_pvalue(chi2, df_model)},
                {"chi2_exog", chi2_exog}, {"df_exog", n_endog}, {"p_exog", chi2_pvalue(chi2_exog, n_endog)},
                {"k_vars", ks}, {"first_stages", first_stages}};
    if (binary) {
        if (fweights == nullptr) {
            out["N_cds"] = static_cast<int64_t>(n_cds);
            out["N_cdf"] = static_cast<int64_t>(n_cdf);
        } else {
            out["N_cds"] = n_cds;
            out["N_cdf"] = n_cdf;
        }
    }
    if (fweights != nullptr) {
        out["n_rows"] = n;  // the e(sample) handshake counts rows, not weights
        out["sum_w"] = n_obs;
    }
    if (level_set) out["level"] = level;
    if (emit_v) {
        out["e_b"] = {{"names", names}, {"values", delta}};
        add_e_v(out, names, V);
    }
    add_warnings(out, g.warnings);
    return out;
}

// The least-squares regression of the endogenous regressor on the exogenous
// regressors and instruments over every row where those are present, by column
// name (intercept "(intercept)"), with the residual variance over N.
struct ReducedFormByName {
    std::vector<std::string> names;
    std::vector<double> coef;
    double ln_sigma = 0.0;
};

std::optional<ReducedFormByName> reduced_form_by_name(const Dataset& d, const char* cmd,
                                                      const std::vector<std::string>& endog,
                                                      const std::vector<std::string>& exog,
                                                      const std::vector<std::string>& instr) {
    if (endog.size() != 1) return std::nullopt;
    std::vector<std::string> xs = exog;
    xs.insert(xs.end(), instr.begin(), instr.end());
    GlmInputs rf;
    try {
        rf = load_glm(d, cmd, endog[0], xs);
    } catch (const EngineError&) {
        return std::nullopt;
    }
    if (rf.n <= rf.k || rf.k < 1) return std::nullopt;
    const FixedDesignOls ols(rf.X, rf.n, rf.k);
    if (!ols.invertible()) return std::nullopt;
    ReducedFormByName out;
    out.names = rf.names;
    out.coef = ols.coefficients(rf.y.data());
    const std::vector<double> e = ols.residuals(rf.y.data(), out.coef);
    const double var = la::sumsq(e.data(), rf.n) / static_cast<double>(rf.n);
    if (!(var > 0.0)) return std::nullopt;
    out.ln_sigma = 0.5 * std::log(var);
    return out;
}

// The rank of a symmetric k x k covariance as a generalized inverse counts it: a
// sweep in column order keeps an index whose diagonal is positive and whose
// remaining pivot exceeds 1e-12 of that diagonal, and sweeps it out of the rest.
int matrix_rank(const std::vector<double>& V, int k) {
    const size_t K = static_cast<size_t>(std::max(k, 0));
    std::vector<double> M(V.begin(), V.begin() + static_cast<std::ptrdiff_t>(K * K));
    int rank = 0;
    for (size_t p = 0; p < K; ++p) {
        const double d0 = V[p * K + p], pivot = M[p * K + p];
        if (!(d0 > 0.0) || !(pivot > 1e-12 * d0)) continue;
        ++rank;
        for (size_t i = p + 1; i < K; ++i) {
            const double mip = M[i * K + p];
            for (size_t j = p + 1; j < K; ++j) M[i * K + j] -= mip * M[p * K + j] / pivot;
        }
    }
    return rank;
}

// e(rules) as ivprobit posts it: the rows of the perfect-prediction screen of
// `_rmcoll ..., logit expand` (one all-zero row when no rule fired).
void append_rules(json& rows, json& names, const std::vector<BinaryPerfectRule>& rules,
                  const std::vector<std::string>& design_names) {
    if (rules.empty()) {
        rows.push_back(json::array({0, 0, 0, 0}));
        names.push_back("r1");
        return;
    }
    for (const BinaryPerfectRule& r : rules) {
        rows.push_back(json::array({r.op, r.rhs, r.interp, r.dropped}));
        names.push_back(binary_rule_name(r, design_names, true));
    }
}

int run_ivml(const std::vector<std::string>& a, IvKind kind, const char* cmd) {
    std::string data = opt(a, "--data"), y = opt(a, "--y"), xcsv = opt(a, "--x");
    std::string endog_csv = opt(a, "--endog"), instr_csv = opt(a, "--instruments");
    // --vce default "iid": opt() with a default leaves an omitted flag unconsumed,
    // so a plain invocation keeps the model-based (observed-information) SEs.
    std::string vce = opt(a, "--vce", "iid");
    std::string cluster_var = opt(a, "--cluster");
    // --weight W --wtype fw|iw|pw: Stata's [fweight=] [iweight=] [pweight=] (ivprobit and
    // ivtobit accept fweights, pweights and iweights). The likelihood counts row i w_i
    // times under each; fw makes e(N) and the counts Sum w; pw takes the sandwich VCE.
    const std::string weight_var = opt(a, "--weight"), wtype = opt(a, "--wtype");
    cecon::WeightKind wkind = cecon::WeightKind::None;
    if (!weight_var.empty() || !wtype.empty()) {
        if (weight_var.empty()) throw EngineError("bad_input", std::string(cmd) + ": --wtype requires --weight");
        if (wtype == "fw" || wtype == "fweight") wkind = cecon::WeightKind::Frequency;
        else if (wtype == "iw" || wtype == "iweight") wkind = cecon::WeightKind::Importance;
        else if (wtype == "pw" || wtype == "pweight") wkind = cecon::WeightKind::Probability;
        else throw EngineError("bad_input", std::string(cmd) + ": --wtype must be fw, iw or pw");
    }
    const bool is_tobit = (kind == IvKind::Tobit);
    std::string lls = is_tobit ? opt(a, "--ll") : std::string();
    std::string uls = is_tobit ? opt(a, "--ul") : std::string();
    // BUG-1500: Newey's two-step estimator (iv_twostep_reply), probit or tobit steps.
    const bool twostep = has(a, "--twostep");

    if (data_missing(data) || y.empty() || endog_csv.empty() || instr_csv.empty()) {
        std::fprintf(stderr,
                     "usage: cobra %s --data f.hbin --y Y --endog E --instruments Z1,Z2 [--x X1,X2]\n"
                     "       %s[--vce iid|robust|cluster] [--cluster C] [--level P] [--keepif EXPR] [--out f.json]\n"
                     "  %s with an endogenous regressor, by full-information ML:\n"
                     "    Y* = E*a + X*b + u ;  E = X*p1 + Z*p2 + v ;  (u,v) bivariate normal\n"
                     "  --endog E                the endogenous regressor (exactly one)\n"
                     "  --instruments Z1,Z2      the EXCLUDED instruments (--x stays in both equations)\n"
                     "%s"
                     "  --vce cluster            needs --cluster C.\n",
                     cmd, std::string(std::string(cmd).size() + 8, ' ').c_str(),
                     is_tobit ? "tobit" : "probit",
                     is_tobit ? "  --ll L / --ul U          censoring limits; at least one is required\n"
                              : "  --twostep                Newey's two-step estimator instead (one or more --endog)\n");
        return 2;
    }
    if (vce != "iid" && vce != "robust" && vce != "cluster") {
        std::fprintf(stderr, "%s: --vce must be one of iid|robust|cluster (got %s).\n", cmd, vce.c_str());
        return 2;
    }
    if (twostep && vce != "iid")
        throw EngineError("bad_input", std::string(cmd) + ": --twostep has its own covariance; "
                          "--vce robust|cluster is the ML estimator's");
    if (vce == "cluster" && cluster_var.empty()) {
        std::fprintf(stderr, "%s: --vce cluster requires --cluster C.\n", cmd);
        return 2;
    }
    bool level_set = has(a, "--level");
    double level = std::stod(opt(a, "--level", "95"));
    if (level_set && (level < 10.0 || level > 99.99)) {
        std::fprintf(stderr, "%s: --level must be in [10, 99.99] (got %s).\n", cmd,
                     opt(a, "--level").c_str());
        return 2;
    }
    // Asymptotic z inference throughout — Stata's IV-ML models report z, not t.
    const double zc = z_critical(level == 95.0 ? 0.05 : 1.0 - level / 100.0);

    const bool has_ll = !lls.empty(), has_ul = !uls.empty();
    // `--ll min` / `--ul max`: Stata's bare ll / ul, the outcome's minimum / maximum
    // over the estimation sample (set once the sample is loaded).
    const bool ll_at_min = lls == "min", ul_at_max = uls == "max";
    double ll_lim = has_ll && !ll_at_min ? std::stod(lls) : 0.0;
    double ul_lim = has_ul && !ul_at_max ? std::stod(uls) : 0.0;
    if (is_tobit && !has_ll && !has_ul)
        throw EngineError("bad_input",
            std::string(cmd) + ": at least one of --ll L / --ul U is required (an uncensored "
            "outcome is `ivregress`, not ivtobit)");
    if (is_tobit && has_ll && has_ul && !ll_at_min && !ul_at_max && !(ll_lim < ul_lim))
        throw EngineError("bad_input", std::string(cmd) + ": --ll must be strictly below --ul");

    std::vector<std::string> endog = split_csv(endog_csv);
    std::vector<std::string> instr = split_csv(instr_csv);
    std::vector<std::string> exog = xcsv.empty() ? std::vector<std::string>() : split_csv(xcsv);
    // ONE endogenous regressor. With p > 1 the conditional distribution of u given
    // the reduced-form residuals is driven by a full p×p Σ_v and a p-vector of
    // correlations, which is a different likelihood — not a loop over this one. An
    // honest reject is parity; a silent single-endog answer to a two-endog question
    // is not.
    if (endog.size() != 1 && !(twostep && !endog.empty()))
        throw EngineError("unsupported",
            std::string(cmd) + ": exactly one endogenous regressor is supported (got " +
            std::to_string(endog.size()) + "); multiple endogenous regressors need the "
            "multivariate reduced form, which this build does not implement");
    if (instr.size() < endog.size())
        throw EngineError("bad_input",
            std::string(cmd) + ": the model is under-identified — " + std::to_string(instr.size()) +
            " excluded instrument(s) for " + std::to_string(endog.size()) + " endogenous regressor(s)");
    for (const auto& v : endog)
        if (v.find_first_of(".#()") != std::string::npos)
            throw EngineError("unsupported",
                std::string(cmd) + ": --endog takes plain variable names (got '" + v + "')");
    for (const auto& v : instr)
        if (v.find_first_of(".#()") != std::string::npos)
            throw EngineError("unsupported",
                std::string(cmd) + ": --instruments takes plain variable names (got '" + v + "')");
    for (const auto& v : exog)
        for (const auto& e : endog)
            if (v == e)
                throw EngineError("bad_input",
                    std::string(cmd) + ": '" + v + "' is listed in both --x and --endog");
    for (const auto& v : exog)
        for (const auto& z : instr)
            if (v == z)
                throw EngineError("bad_input",
                    std::string(cmd) + ": '" + v + "' is listed in both --x and --instruments");

    const EsampleRequest esreq = esample_request(a, cmd);
    const std::string original_data = data, keepif = opt(a, "--keepif");
    // ivtobit's reduced-form start (IvReducedFormStart) comes from every row with the
    // endogenous regressor, the exogenous regressors and the instruments present,
    // whatever the `if` and the outcome: computed on the unfiltered data before the
    // fit's own sample is loaded.
    std::optional<ReducedFormByName> tobit_start;
    if (is_tobit) tobit_start = reduced_form_by_name(acquire_data(original_data), cmd, endog, exog, instr);
    data = maybe_keepif(data, keepif);
    const Dataset& ds = acquire_data(data);
    std::vector<std::string> cluster_names;
    if (!cluster_var.empty()) cluster_names.push_back(cluster_var);
    // One load, one listwise sample, for BOTH equations.
    std::vector<std::string> allx = endog;
    allx.insert(allx.end(), instr.begin(), instr.end());
    allx.insert(allx.end(), exog.begin(), exog.end());
    GlmInputs g = load_glm(ds, cmd, y, allx, cluster_names, weight_var, wkind);
    if (wkind == cecon::WeightKind::Probability && vce == "iid")
        throw EngineError("bad_input", std::string(cmd) + ": [pweight=] requires --vce robust or cluster");
    // The two-step estimator takes fweights only (ivprobit.ado / ivtobit.ado refuse
    // the others with r(498) before estimating).
    if (twostep && wkind != cecon::WeightKind::None && wkind != cecon::WeightKind::Frequency)
        throw EngineError("bad_input", std::string(cmd) + ", twostep: only fweights may be used "
                          "with the two-step estimator");
    const double* twostep_fw = twostep && !g.weights.empty() ? g.weights.data() : nullptr;
    require_sample(g.n);  // BUG-1269: r(2000) "no observations" / r(2001) for one row
    // The outcome's range over the sample: the bare limits, and ivtobit's e(tobitll) /
    // e(tobitul) for a side not censored (ivtobit.ado: minimum - 1 / maximum + 1).
    const double y_min = *std::min_element(g.y.begin(), g.y.end());
    const double y_max = *std::max_element(g.y.begin(), g.y.end());
    if (ll_at_min) ll_lim = y_min;
    if (ul_at_max) ul_lim = y_max;
    if (is_tobit && has_ll && has_ul && !(ll_lim < ul_lim))
        throw EngineError("bad_input", std::string(cmd) + ": no uncensored observations");
    if (g.k < 1 || g.names.back() != "(intercept)")
        throw EngineError("bad_input", std::string(cmd) + ": internal design has no intercept column");
    if (!is_tobit && !check_binary(g.y, cmd, y)) return 2;
    // An outcome that does not vary is refused before any perfect-prediction screen,
    // r(2000) (vs-stata bank 2eb95e73 `bysort rep78: ivprobit ...`, groups 1 and 2: all
    // foreign == 0, "outcome does not vary; remember: ...").
    if (!is_tobit && !check_outcome_varies(g.y, cmd)) return 2;
    if (vce == "cluster" && (g.cluster.empty() || g.cluster[0].n_levels < 2))
        throw EngineError("bad_input",
            std::string(cmd) + ": vce(cluster) requires at least 2 clusters, but the cluster "
            "variable has " + std::to_string(g.cluster.empty() ? 0 : g.cluster[0].n_levels));

    // Column bookkeeping. Every requested endog/instrument must still be present —
    // if build_model dropped one as collinear, say so instead of silently fitting a
    // different model than the one asked for.
    const int icons = g.k - 1;
    std::vector<int> ie, iz, ix;
    std::vector<bool> claimed(static_cast<size_t>(g.k), false);
    claimed[static_cast<size_t>(icons)] = true;
    for (const auto& v : endog) {
        int j = find_name(g.names, v);
        if (j < 0 || j == icons)
            throw EngineError("bad_input",
                std::string(cmd) + ": endogenous regressor '" + v + "' is not in the fitted design "
                "(collinear or dropped)");
        ie.push_back(j);
        claimed[static_cast<size_t>(j)] = true;
    }
    for (const auto& v : instr) {
        int j = find_name(g.names, v);
        if (j < 0 || j == icons)
            throw EngineError("bad_input",
                std::string(cmd) + ": instrument '" + v + "' is not in the fitted design "
                "(collinear or dropped)");
        iz.push_back(j);
        claimed[static_cast<size_t>(j)] = true;
    }
    for (int j = 0; j < g.k; ++j)
        if (!claimed[static_cast<size_t>(j)]) ix.push_back(j);  // expanded --x, in load order

    // ivprobit's perfect-prediction screen over the structural regressors, included
    // exogenous first, as `probit` itself screens them ([R] logit, Model identification).
    std::vector<char> x_omitted(ix.size(), 0);
    // A factor's base level keeps its `<level>b.<var>` column (held at 0) in both
    // equations of e(b), for both commands (vs-stata bank 3b360d83 `ivtobit mpg
    // i.foreign (weight = ...)`: mpg:0b.foreign mpg:1.foreign ... weight:0b.foreign).
    // The base-level positions are in the loaded design (endogenous, instruments,
    // exogenous, constant); here the exogenous columns go first and retain their
    // original relative order.
    std::vector<BinaryBaseLevel> bases = binary_base_levels(ds, exog, g);
    for (auto& b : bases)
        b.before = static_cast<int>(std::lower_bound(ix.begin(), ix.end(), b.before) - ix.begin());
    std::vector<BinaryPerfectRule> rule_rows;      // ivprobit's e(rules), in screen order
    std::vector<std::string> rule_design_names;    // the names those rules' columns index
    if (!is_tobit) {
        std::vector<int> scol(ix);
        scol.insert(scol.end(), ie.begin(), ie.end());
        scol.push_back(icons);
        std::vector<const double*> structural_cols;
        std::vector<std::string> structural_names;
        for (int c : scol) {
            structural_cols.push_back(g.X.data() + static_cast<std::ptrdiff_t>(c) * g.n);
            structural_names.push_back(g.names[static_cast<size_t>(c)]);
        }
        const auto Xc = gather_columns(structural_cols, g.n);
        const int kscr = static_cast<int>(scol.size());
        const BinaryPerfectScreen s =
            binary_screen_with_bases(Xc.data(), g.n, kscr, kscr - 1, g.y.data(), bases);
        // Stata words an inestimable rule `x > c` or `x <= c` (e(rules) code 3 counts
        // the boundary in: vs-stata bank 57ce38f7, group rep78 == .: foreign is 1 only
        // at mpg == 14, "outcome = mpg <= 14 predicts data perfectly").
        if (s.inestimable) {
            const BinaryPerfectRule& r = s.rules.back();
            std::fprintf(stderr, "%s: outcome = %s %s %.17g predicts data perfectly; r(2000)\n", cmd,
                         binary_rule_name(r, structural_names, false).c_str(), r.op == 2 ? ">" : "<=", r.rhs);
            return 2;
        }
        if (twostep) {
            std::vector<int> rcol(iz);
            rcol.insert(rcol.end(), ix.begin(), ix.end());
            rcol.push_back(icons);
            const int krf = static_cast<int>(rcol.size());
            std::vector<double> Xr(static_cast<size_t>(g.n) * krf);
            for (int c = 0; c < krf; ++c)
                std::copy(g.X.begin() + static_cast<std::ptrdiff_t>(rcol[static_cast<size_t>(c)]) * g.n,
                          g.X.begin() + static_cast<std::ptrdiff_t>(rcol[static_cast<size_t>(c)] + 1) * g.n,
                          Xr.begin() + static_cast<std::ptrdiff_t>(c) * g.n);
            const BinaryPerfectScreen rs = binary_perfect_screen(Xr.data(), g.n, krf, krf - 1, g.y.data());
            if (rs.inestimable) {
                const BinaryPerfectRule& r = rs.rules.back();
                std::fprintf(stderr, "%s: outcome = %s %s %.17g predicts data perfectly; r(2000)\n", cmd,
                             g.names[static_cast<size_t>(rcol[static_cast<size_t>(r.col)])].c_str(),
                             r.op == 2 ? ">" : "<=", r.rhs);
                return 2;
            }
            if (!s.rules.empty() || !rs.rules.empty())
                throw EngineError("unsupported",
                    std::string(cmd) + ", twostep: a regressor predicts the outcome perfectly; this "
                    "build does not drop it from the two-step fit");
            const double* yv = g.y.data();
            json out = iv_twostep_reply(
                cmd,
                [yv, twostep_fw](const std::vector<double>& d, int64_t rows, int k) {
                    return twostep_probit(d, rows, k, yv, twostep_fw);
                },
                g, ie, iz, ix, icons, endog, instr, level_set, level, zc, has(a, "--emit-v"), twostep_fw);
            // e(rules): the structural screen's row, then the reduced form's.
            json rules = json::array(), rules_names = json::array();
            append_rules(rules, rules_names, s.rules, structural_names);
            append_rules(rules, rules_names, rs.rules, structural_names);
            out["rules"] = std::move(rules);
            out["rules_names"] = std::move(rules_names);
            if (esreq.active()) emit_esample(esreq, cmd, original_data, keepif, false, {g.keep, &ds}, out);
            emit(out, opt(a, "--out"));
            return 0;
        }
        rule_rows = s.rules;
        rule_design_names = structural_names;
        for (const BinaryPerfectRule& r : s.rules) {
            const std::string nm = binary_rule_name(r, structural_names, false);
            if (r.col >= 0) {
                const size_t j = static_cast<size_t>(r.col);
                if (j >= ix.size())
                    throw EngineError("bad_input",
                        std::string(cmd) + ": " + nm + " predicts the outcome perfectly; "
                        "may not drop an endogenous regressor");
                x_omitted[j] = 1;
            }
            if (r.op == 1)
                std::fprintf(stderr, "note: %s != %.17g predicts %s perfectly; %s omitted and %lld obs not used.\n",
                             nm.c_str(), r.rhs, r.interp == 1 ? "success" : "failure", nm.c_str(),
                             static_cast<long long>(r.dropped));
            else
                std::fprintf(stderr, "note: outcome = %s %s %.17g predicts data perfectly except for %s == %.17g "
                             "subsample; %s omitted and %lld obs not used.\n", nm.c_str(), r.op == 2 ? ">" : "<",
                             r.rhs, nm.c_str(), r.rhs, nm.c_str(), static_cast<long long>(r.dropped));
        }
        if (!s.rules.empty()) {
            glm_keep_rows(g, s.keep_row);
            require_sample(g.n);
            if (vce == "cluster" && g.cluster[0].n_levels < 2)
                throw EngineError("bad_input", std::string(cmd) + ": vce(cluster) requires at least 2 clusters");
        }
    }
    // Collinearity is removed before the fit, as Stata's _rmcoll does it: a forward pass
    // over the constant and then the listed regressors in order, keeping the earlier of
    // a collinear set (core/collinear.h). The rows are those the perfect-prediction
    // rules left, where removing an indicator's rows can make the remaining indicators
    // sum to one (vs-stata bank 3972aaf8 `ivprobit foreign i.rep78 (weight = ...)`: "5.rep78
    // omitted because of collinearity"), and every row when no rule fired. An omitted
    // exogenous regressor stays in both equations of e(b) as `o.name`, held at 0.
    // The two-step forms returned above.
    const auto column = [&](int index) { return g.X.data() + static_cast<std::ptrdiff_t>(index) * g.n; };
    // The keep flags of `cols` (design indices) after the constant, in that order.
    const auto keep_after_constant = [&](const std::vector<int>& cols) {
        std::vector<const double*> c{column(icons)};
        for (int j : cols) c.push_back(column(j));
        const auto X = gather_columns(c, g.n);
        std::vector<char> keep = collinear_keep_mask(X.data(), g.n, static_cast<int>(c.size()));
        keep.erase(keep.begin());
        return keep;
    };
    const auto kept_exog_positions = [&]() {
        std::vector<size_t> out;
        for (size_t j = 0; j < ix.size(); ++j)
            if (!x_omitted[j]) out.push_back(j);
        return out;
    };
    // Printed above the table (the reply's warnings; the console prefixes "note: ").
    const auto note_collinear = [&g](const std::string& name) {
        std::fprintf(stderr, "note: %s omitted because of collinearity.\n", name.c_str());
        g.warnings.push_back(name + " omitted because of collinearity.");
    };
    // r(498) in each ado's words (ivprobit.ado CheckEndogDropped, ivrmcollin).
    const auto refuse_dropped_endog = [&]() {
        throw EngineError("bad_input", is_tobit ? "may not drop an endogenous regressor"
                                                : "dropping an endogenous variable is not allowed");
    };
    if (!twostep) {
        const std::vector<size_t> kx = kept_exog_positions();
        std::vector<int> cols;
        if (!is_tobit) {
            // ivprobit: the exogenous regressors, then the endogenous ones (`_rmcoll lhs
            // exog end1, logit expand`); each omitted one is an e(rules) row (4, 0, 0, 0)
            // after the perfect-prediction rows (as logit's, cmds_mle.cpp binary_screen_glm).
            for (size_t j : kx) cols.push_back(ix[j]);
            cols.insert(cols.end(), ie.begin(), ie.end());
        } else {
            // ivtobit: the endogenous regressors, then the exogenous ones (ivrmcollin's
            // `_rmdcoll depvar envars exvars`): an exogenous regressor collinear with an
            // endogenous one is the one omitted.
            cols.insert(cols.end(), ie.begin(), ie.end());
            for (size_t j : kx) cols.push_back(ix[j]);
        }
        const std::vector<char> keep = keep_after_constant(cols);
        const size_t x_at = is_tobit ? ie.size() : 0, e_at = is_tobit ? 0 : kx.size();
        for (size_t t = 0; t < ie.size(); ++t)
            if (!keep[e_at + t]) refuse_dropped_endog();
        for (size_t t = 0; t < kx.size(); ++t) {
            if (keep[x_at + t]) continue;
            const size_t x = kx[t];
            x_omitted[x] = 1;
            if (!is_tobit) {
                BinaryPerfectRule collinear;  // e(rules) op 4: omitted because of collinearity
                collinear.col = static_cast<int>(x);
                collinear.op = 4;
                rule_rows.push_back(collinear);
            }
            note_collinear(g.names[static_cast<size_t>(ix[x])]);
        }
    }
    // The instruments. ivprobit checks them together with the exogenous regressors,
    // instruments first (`_rmcoll inst exog, expand`): an instrument collinear with an
    // earlier one, or an exogenous regressor collinear with the instruments, is
    // omitted (`o.name` in e(b)). ivtobit (ivrmcollin) checks the instruments among
    // themselves (`_rmcoll ivvars, expand`, omitted as `o.name`), then drops from the
    // list every instrument that the regressors and the constant already span
    // (`_rmcoll2list`): it leaves e(b) altogether.
    std::vector<char> z_omitted(iz.size(), 0), z_dropped(iz.size(), 0);
    if (!twostep) {
        const std::vector<size_t> kx = kept_exog_positions();
        std::vector<int> cols(iz);
        if (!is_tobit)
            for (size_t j : kx) cols.push_back(ix[j]);
        const std::vector<char> keep = keep_after_constant(cols);
        for (size_t t = 0; t < iz.size(); ++t)
            if (!keep[t]) {
                z_omitted[t] = 1;
                note_collinear(g.names[static_cast<size_t>(iz[t])]);
            }
        if (!is_tobit) {
            for (size_t t = 0; t < kx.size(); ++t)
                if (!keep[iz.size() + t]) {
                    x_omitted[kx[t]] = 1;
                    note_collinear(g.names[static_cast<size_t>(ix[kx[t]])]);
                }
        } else {
            // The union of the two lists in order, the regressors first: an instrument
            // the regressors and the instruments kept before it span leaves the list.
            std::vector<int> spanned(ie);
            for (size_t j : kx) spanned.push_back(ix[j]);
            for (size_t t = 0; t < iz.size(); ++t) {
                if (z_omitted[t]) continue;
                spanned.push_back(iz[t]);
                if (keep_after_constant(spanned).back()) continue;
                spanned.pop_back();
                z_dropped[t] = 1;
                note_collinear(g.names[static_cast<size_t>(iz[t])]);
            }
        }
    }
    if (is_tobit && twostep) {
        const double* yv = g.y.data();
        json out = iv_twostep_reply(
            cmd,
            [=](const std::vector<double>& d, int64_t rows, int k) {
                return twostep_tobit(d, rows, k, yv, has_ll, ll_lim, has_ul, ul_lim, twostep_fw);
            },
            g, ie, iz, ix, icons, endog, instr, level_set, level, zc, has(a, "--emit-v"), twostep_fw);
        int64_t n_lc = 0, n_rc = 0;
        double w_lc = 0.0, w_rc = 0.0, w_all = 0.0;  // fweights: the counts are sums of w
        for (size_t i = 0; i < g.y.size(); ++i) {
            const double v = g.y[i], wi = twostep_fw == nullptr ? 1.0 : twostep_fw[i];
            const bool lower = has_ll && v <= ll_lim;
            const bool upper = !lower && has_ul && v >= ul_lim;
            n_lc += lower;
            n_rc += upper;
            w_all += wi;
            if (lower) w_lc += wi;
            if (upper) w_rc += wi;
        }
        if (twostep_fw == nullptr) {
            out["n_left_censored"] = n_lc;
            out["n_right_censored"] = n_rc;
            out["n_uncensored"] = g.n - n_lc - n_rc;
        } else {
            out["n_left_censored"] = w_lc;
            out["n_right_censored"] = w_rc;
            out["n_uncensored"] = w_all - w_lc - w_rc;
        }
        if (has_ll) out["ll_limit"] = ll_lim;
        if (has_ul) out["ul_limit"] = ul_lim;
        out["tobit_ll"] = has_ll ? ll_lim : y_min - 1.0;
        out["tobit_ul"] = has_ul ? ul_lim : y_max + 1.0;
        if (esreq.active()) emit_esample(esreq, cmd, original_data, keepif, false, {g.keep, &ds}, out);
        emit(out, opt(a, "--out"));
        return 0;
    }
    // The exogenous regressors the fit keeps (ix_all keeps every one, for the stripe).
    const std::vector<int> ix_all = ix;
    ix.clear();
    for (size_t j = 0; j < ix_all.size(); ++j)
        if (!x_omitted[j]) ix.push_back(ix_all[j]);
    // The instruments: iz_all those left in the list (an omitted one keeps its `o.`
    // column), iz those the fit uses.
    std::vector<int> iz_all;
    std::vector<char> iz_all_omitted;
    {
        std::vector<int> fit;
        for (size_t t = 0; t < iz.size(); ++t) {
            if (z_dropped[t]) continue;
            iz_all.push_back(iz[t]);
            iz_all_omitted.push_back(z_omitted[t]);
            if (!z_omitted[t]) fit.push_back(iz[t]);
        }
        iz = std::move(fit);
    }
    // ivtobit counts the instruments left in its list, omitted ones included, against
    // the endogenous regressors (ivrmcollin: r(481) "equation not identified").
    if (is_tobit && iz_all.size() < ie.size())
        throw EngineError("under_identified", std::string(cmd) + ": under-identified: fewer instruments "
                          "than endogenous regressors once the collinear ones are dropped");
    // ivtobit's starting values come from the reduced form over the variables kept.
    if (is_tobit && (ix.size() != ix_all.size() || iz.size() != z_dropped.size())) {
        std::vector<std::string> xk, zk;
        for (int j : ix) xk.push_back(g.names[static_cast<size_t>(j)]);
        for (int j : iz) zk.push_back(g.names[static_cast<size_t>(j)]);
        tobit_start = reduced_form_by_name(acquire_data(original_data), cmd, endog, xk, zk);
    }

    const int ne = static_cast<int>(ie.size()), nz = static_cast<int>(iz.size());
    const int nx = static_cast<int>(ix.size());
    const int ks = ne + nx + 1, kw = nx + nz + 1;
    const int64_t n = g.n;
    std::vector<double> Xs(static_cast<size_t>(n) * ks), Xw(static_cast<size_t>(n) * kw);
    std::vector<std::string> sname, wname;
    auto put = [&](std::vector<double>& D, int dst, int src) {
        const double* s = g.X.data() + static_cast<int64_t>(src) * n;
        std::copy(s, s + n, D.data() + static_cast<int64_t>(dst) * n);
    };
    { int c = 0;
      for (int j : ie) { put(Xs, c++, j); sname.push_back(g.names[static_cast<size_t>(j)]); }
      for (int j : ix) { put(Xs, c++, j); sname.push_back(g.names[static_cast<size_t>(j)]); }
      put(Xs, c, icons); sname.push_back("_cons"); }
    { int c = 0;
      for (int j : ix) { put(Xw, c++, j); wname.push_back(g.names[static_cast<size_t>(j)]); }
      for (int j : iz) { put(Xw, c++, j); wname.push_back(g.names[static_cast<size_t>(j)]); }
      put(Xw, c, icons); wname.push_back("_cons"); }
    // y2 = the endogenous regressor's own column (Xs's first column, by construction).
    const double* y2 = Xs.data();

    IvReducedFormStart start;
    bool start_ok = tobit_start.has_value();
    for (size_t c = 0; start_ok && c < wname.size(); ++c) {
        const int j = find_name(tobit_start->names, wname[c] == "_cons" ? "(intercept)" : wname[c]);
        if (j < 0) start_ok = false;
        else start.pi.push_back(tobit_start->coef[static_cast<size_t>(j)]);
    }
    start.ln_sigma_v = start_ok ? tobit_start->ln_sigma : 0.0;
    // --iterate N: iterate(#), the most Newton steps of the joint fit.
    const int maxiter = has(a, "--iterate") ? std::stoi(opt(a, "--iterate")) : 300;
    if (maxiter < 0) throw EngineError("bad_input", std::string(cmd) + ": --iterate must be >= 0");
    const double* w = g.weights.empty() ? nullptr : g.weights.data();
    double wsum = static_cast<double>(n);  // e(N): Sum w under fweights
    if (w != nullptr && wkind == cecon::WeightKind::Frequency) {
        wsum = 0.0;
        for (int64_t i = 0; i < n; ++i) wsum += w[i];
    }
    IvmlResult r = is_tobit
        ? ivtobit_fit(Xs.data(), Xw.data(), n, ks, kw, g.y.data(), y2, has_ll, ll_lim, has_ul, ul_lim,
                      start_ok ? &start : nullptr, maxiter, w)
        : ivprobit_fit(Xs.data(), Xw.data(), n, ks, kw, g.y.data(), y2, maxiter, w);
    if (!r.ok)
        throw EngineError("no_convergence",
            std::string(cmd) + ": MLE failed (singular information matrix or non-convergent fit).");
    const int np = r.np;

    // V = bread (iid) or a sandwich bread·meat·bread over the per-observation score
    // rows of the FULL θ — structural δ, reduced-form Π, athrho and the ln σ's all
    // in one block, so corr and sd inherit the robust variance too (Stata prints
    // "Robust std. err." over those rows as well, not just the coefficients).
    //
    // SMALL-SAMPLE FACTOR. Stata's ML multiplier, NOT the regression-style
    // (N−1)/(N−K)·G/(G−1) that vcov.cpp applies to feols/2SLS:
    //   vce(robust)  → N/(N−1)
    //   vce(cluster) → G/(G−1)
    // Same P5 precedent as logit/probit/tobit (cmds_mle.cpp) and the P7 ordered
    // models, and VERIFIED here rather than assumed — tests/unit/test_ivml.cpp
    // asserts every robust SE of the P7 oracle `ivprobit ybin x1 (endog=z),
    // vce(robust)` (N=4,800) and `ivtobit y x1 (endog=z), ll(0) vce(robust)`
    // (N=4,778) against N/(N−1) and matches within the wave tolerance; dropping the
    // factor moves se(endog) to .0386537 against the oracle's .0386577, a 1.0e-4
    // relative miss that those assertions reject.
    std::vector<double> V = r.vcov;
    int n_clusters = 0;
    if (vce == "robust" || vce == "cluster") {
        std::vector<double> S = is_tobit
            ? ivtobit_scores(Xs.data(), Xw.data(), n, ks, kw, g.y.data(), y2, has_ll, ll_lim,
                             has_ul, ul_lim, r)
            : ivprobit_scores(Xs.data(), Xw.data(), n, ks, kw, g.y.data(), y2, r);
        int64_t rows = n;
        const Factor* fac = nullptr;
        double factor;
        if (vce == "cluster") {
            fac = &g.cluster[0];
            n_clusters = fac->n_levels;
            rows = n_clusters;
            factor = static_cast<double>(n_clusters) / (static_cast<double>(n_clusters) - 1.0);
        } else if (w != nullptr && wkind == cecon::WeightKind::Frequency) {
            factor = wsum > 1 ? wsum / (wsum - 1.0) : 1.0;  // N = Sum w under fweights
        } else {
            factor = n > 1 ? static_cast<double>(n) / (static_cast<double>(n) - 1.0) : 1.0;
        }
        // A weighted row's score is w_i s_i; an fweight's w_i copies of s_i enter the
        // meat as w_i s_i s_i' (scaled by sqrt(w_i)) when each row is its own cluster.
        const bool fw_rows = w != nullptr && wkind == cecon::WeightKind::Frequency && fac == nullptr;
        std::vector<double> M(static_cast<size_t>(rows) * np, 0.0);
        for (int64_t i = 0; i < n; ++i) {
            int64_t rr = fac ? fac->codes[static_cast<size_t>(i)] : i;
            const double scale = w == nullptr ? 1.0 : fw_rows ? std::sqrt(w[i]) : w[i];
            for (int p = 0; p < np; ++p)
                M[static_cast<int64_t>(p) * rows + rr] +=
                    w == nullptr ? S[static_cast<int64_t>(p) * n + i] : scale * S[static_cast<int64_t>(p) * n + i];
        }
        std::vector<double> meat(static_cast<size_t>(np) * np, 0.0);
        la::xtx(M.data(), rows, np, meat.data());
        std::vector<double> tmp(static_cast<size_t>(np) * np, 0.0);
        V.assign(static_cast<size_t>(np) * np, 0.0);
        la::sandwich(r.vcov.data(), meat.data(), np, factor, V.data(), tmp.data());
    }
    auto sd = [&](int p) { return std::sqrt(std::max(0.0, V[static_cast<size_t>(p) * np + p])); };
    auto zp = [](double z) {
        return z_twosided_pvalue(z);
    };

    // A parameter the generalized inverse dropped (a fit that ended non-concave) has
    // variance 0: its estimate stands, its z, p and interval are missing, as Stata's
    // table and r(table) show them.
    const auto coef_row = [&](const std::string& name, double b, double se) {
        if (!(se > 0))
            return json{{"name", name}, {"b", b}, {"se", se}, {"z", nullptr}, {"p", nullptr},
                        {"ci_lo", nullptr}, {"ci_hi", nullptr}};
        const double z = b / se;
        return json{{"name", name}, {"b", b}, {"se", se}, {"z", z}, {"p", zp(z)},
                    {"ci_lo", b - zc * se}, {"ci_hi", b + zc * se}};
    };
    json coefs = json::array();
    for (int c = 0; c < ks; ++c)
        coefs.push_back(coef_row(sname[static_cast<size_t>(c)], r.beta[static_cast<size_t>(c)], sd(c)));
    json rf = json::array();
    for (int c = 0; c < kw; ++c)
        rf.push_back(coef_row(wname[static_cast<size_t>(c)], r.pi[static_cast<size_t>(c)], sd(ks + c)));
    // A screened-out exogenous regressor keeps its place in both equations as an
    // omitted term (_b 0, _se 0, no z / p / interval): after the endogenous one in
    // the structural table, first in the reduced form.
    for (size_t j = 0; j < ix_all.size(); ++j) {
        if (!x_omitted[j]) continue;
        const json row = {{"name", g.names[static_cast<size_t>(ix_all[j])]}, {"b", 0.0}, {"se", 0.0},
                          {"z", nullptr}, {"p", nullptr}, {"ci_lo", nullptr}, {"ci_hi", nullptr}};
        coefs.insert(coefs.begin() + static_cast<std::ptrdiff_t>(ne + j), row);
        rf.insert(rf.begin() + static_cast<std::ptrdiff_t>(j), row);
    }
    // An omitted instrument keeps its place in the reduced form the same way, after
    // the exogenous regressors.
    for (size_t t = 0; t < iz_all.size(); ++t) {
        if (!iz_all_omitted[t]) continue;
        const json row = {{"name", g.names[static_cast<size_t>(iz_all[t])]}, {"b", 0.0}, {"se", 0.0},
                          {"z", nullptr}, {"p", nullptr}, {"ci_lo", nullptr}, {"ci_hi", nullptr}};
        rf.insert(rf.begin() + static_cast<std::ptrdiff_t>(ix_all.size() + t), row);
    }

    // ANCILLARY ROWS. Reported in their TRANSFORMED metrics, exactly as Stata does:
    //   corr = tanh(athrho), se = (1−corr²)·se(athrho)   [delta method]
    //        CI = tanh(athrho ± z·se(athrho))            [NOT corr ± z·se(corr)]
    //   sd   = exp(lnσ),     se = sd·se(lnσ)             [delta method]
    //        CI = exp(lnσ ± z·se(lnσ))                   [NOT sd ± z·se(sd)]
    // The CIs are built by transforming the endpoints of the SYMMETRIC interval in
    // θ's own metric, which is why they come out asymmetric around the point
    // estimate — the oracle's corr CI [−.1364806, −.0072521] around −.0721692 is
    // .0643 below and .0649 above, and a b±z·se interval would be neither.
    const double ath = r.theta[static_cast<size_t>(r.i_athrho)], se_ath = sd(r.i_athrho);
    const double rho = std::tanh(ath);
    json corr = {{"name", "corr(e." + endog[0] + ",e." + y + ")"},
                 {"b", rho}, {"se", (1.0 - rho * rho) * se_ath},
                 {"ci_lo", std::tanh(ath - zc * se_ath)}, {"ci_hi", std::tanh(ath + zc * se_ath)},
                 {"athrho", ath}, {"se_athrho", se_ath}};
    if (!(se_ath > 0)) {  // athrho dropped by the generalized inverse: no se, no interval
        corr["se"] = nullptr;
        corr["ci_lo"] = nullptr;
        corr["ci_hi"] = nullptr;
    }
    json sds = json::array();
    auto sd_row = [&](const char* nm, int idx) {
        const double l = r.theta[static_cast<size_t>(idx)], sl = sd(idx);
        return json{{"name", nm}, {"b", std::exp(l)}, {"se", std::exp(l) * sl},
                    {"ci_lo", std::exp(l - zc * sl)}, {"ci_hi", std::exp(l + zc * sl)}};
    };
    if (is_tobit) sds.push_back(sd_row(("sd(e." + y + ")").c_str(), r.i_lnse));
    sds.push_back(sd_row(("sd(e." + endog[0] + ")").c_str(), r.i_lnsv));

    // Model Wald χ² over the structural SLOPES only — [endog, x…], excluding the
    // constant. That is Stata's chi2(2) here (endog + x1), not chi2(3). A slope the
    // generalized inverse dropped (variance 0) cannot be tested and leaves the test,
    // as `test` drops its constraint: df counts the testable slopes, and with none
    // the statistic is missing (vs-stata bank 2eb95e73, group rep78 == 5: e(chi2) .,
    // e(df_m) 0).
    std::vector<int> testable;
    for (int i = 0; i < ks - 1; ++i)
        if (V[static_cast<size_t>(i) * np + i] > 0) testable.push_back(i);
    const int nslope = static_cast<int>(testable.size());
    double chi2 = 0;
    if (nslope > 0) {
        std::vector<double> Vs(static_cast<size_t>(nslope) * nslope);
        for (int i = 0; i < nslope; ++i)
            for (int j = 0; j < nslope; ++j)
                Vs[static_cast<size_t>(i) * nslope + j] =
                    V[static_cast<size_t>(testable[static_cast<size_t>(i)]) * np + testable[static_cast<size_t>(j)]];
        if (la::spd_inverse(Vs.data(), nslope) == 0)
            for (int i = 0; i < nslope; ++i)
                for (int j = 0; j < nslope; ++j)
                    chi2 += r.beta[static_cast<size_t>(testable[static_cast<size_t>(i)])] *
                            Vs[static_cast<size_t>(i) * nslope + j] *
                            r.beta[static_cast<size_t>(testable[static_cast<size_t>(j)])];
    }
    // Wald test of exogeneity (corr = 0): the squared t-ratio of athrho, on χ²(1).
    // Taken in ATHRHO's metric — the delta-method se(corr) cancels against the
    // delta-method corr in the ratio only to first order, and Stata's printed
    // chi2(1) = 4.75 on the probit leg matches the athrho ratio, so this is the
    // form, not an equivalent-looking rewrite. Missing when athrho was dropped.
    const double chi2_exog = (se_ath > 0) ? (ath / se_ath) * (ath / se_ath) : 0.0;

    json out = {{"estimator", cmd}, {"n_obs", n}, {"n_dropped_missing", g.n_dropped},
                {"vce", vce}, {"coefs", coefs}, {"rf_coefs", rf},
                {"corr", corr}, {"sd", sds},
                {"endogenous", endog}, {"instruments", instr},
                {"ll", r.ll}, {"ll_exogenous", r.ll_exog},
                {"chi2", chi2}, {"df_chi2", nslope}, {"p_chi2", chi2_pvalue(chi2, nslope)},
                {"chi2_exogeneity", chi2_exog}, {"p_exogeneity", chi2_pvalue(chi2_exog, 1)},
                {"iters", r.iters}, {"converged", r.converged}};
    if (nslope == 0) {
        out["chi2"] = nullptr;
        out["p_chi2"] = nullptr;
    }
    if (!(se_ath > 0)) {
        out["chi2_exogeneity"] = nullptr;
        out["p_exogeneity"] = nullptr;
    }
    if (!r.concave) out["concave"] = false;  // the fit ended on a non-concave iterate
    // The footer's "Exogenous:" list — the reduced form's regressors minus the
    // constant, i.e. the included exogenous x followed by the excluded instruments.
    { json ex = json::array();
      for (int c = 0; c < kw - 1; ++c) ex.push_back(wname[static_cast<size_t>(c)]);
      out["exogenous"] = ex; }
    // fweights: e(N) and the counts are sums of the weights (ivtobit.ado counts
    // `lhs <= ll` times the fweight; vs-stata bank 0795a0bf: e(N) 149, e(N_lc) 38).
    const bool fw_counts = w != nullptr && wkind == cecon::WeightKind::Frequency;
    if (w != nullptr) out["n_rows"] = n;  // the e(sample) handshake counts rows, not weights
    if (fw_counts) {
        out["n_obs"] = wsum;
        out["sum_w"] = wsum;
    } else if (w != nullptr) {
        double sw = 0.0;
        for (int64_t i = 0; i < n; ++i) sw += w[i];
        out["sum_w"] = sw;
    }
    if (is_tobit) {
        double lc = static_cast<double>(r.n_lc), rc = static_cast<double>(r.n_rc);
        if (fw_counts) {
            lc = rc = 0.0;
            for (int64_t i = 0; i < n; ++i) {
                const bool lower = has_ll && g.y[static_cast<size_t>(i)] <= ll_lim;
                if (lower) lc += w[i];
                else if (has_ul && g.y[static_cast<size_t>(i)] >= ul_lim) rc += w[i];
            }
        }
        out["n_uncensored"] = (fw_counts ? wsum : static_cast<double>(n)) - lc - rc;
        out["n_left_censored"] = lc;
        out["n_right_censored"] = rc;
        if (has_ll) out["ll_limit"] = ll_lim;
        if (has_ul) out["ul_limit"] = ul_lim;
        out["tobit_ll"] = has_ll ? ll_lim : y_min - 1.0;
        out["tobit_ul"] = has_ul ? ul_lim : y_max + 1.0;
    }
    if (vce == "cluster") { out["cluster_var"] = cluster_var; out["n_clusters"] = n_clusters; }
    if (level_set) out["level"] = level;
    out["ilog"] = r.ilog;  // e(ilog): the log likelihood at iterations 0..ic
    if (!is_tobit) {
        json rules = json::array(), rules_names = json::array();
        append_rules(rules, rules_names, rule_rows, rule_design_names);
        out["rules"] = std::move(rules);
        out["rules_names"] = std::move(rules_names);
        // e(N_cds) / e(N_cdf): rows whose fitted structural index is above 18 /
        // below -18, the bound ivprobit counts completely determined outcomes by.
        constexpr double kDeterminedIndex = 18.0;
        std::vector<double> index(static_cast<size_t>(n));
        la::mat_vec(Xs.data(), n, ks, r.beta.data(), index.data());
        double n_cds = 0, n_cdf = 0;  // fweights: counted w_i times
        for (int64_t i = 0; i < n; ++i) {
            const double v = index[static_cast<size_t>(i)], wi = fw_counts ? w[i] : 1.0;
            if (v > kDeterminedIndex) n_cds += wi;
            if (v < -kDeterminedIndex) n_cdf += wi;
        }
        out["N_cds"] = n_cds;
        out["N_cdf"] = n_cdf;
    }
    if (has(a, "--emit-v")) {
        // A screened-out exogenous regressor is `<eq>:o.<name>` at 0 with a zero
        // row and column (order entry kNone), in its place in both equations.
        const size_t kNone = static_cast<size_t>(-1);
        std::vector<std::string> names;
        std::vector<size_t> order;
        // `o.name` (`5o.rep78` for a factor level) of an omitted design column.
        const auto omitted_name = [&](int design) {
            std::string name = g.names[static_cast<size_t>(design)];
            const size_t dot = name.find('.');
            if (dot != std::string::npos && name.find('#') == std::string::npos &&
                name.find_first_not_of("0123456789", name.front() == '-' ? 1 : 0) == dot)
                name.insert(dot, "o");
            else
                name.insert(0, "o.");
            return name;
        };
        // One equation: its leading columns [0, lead), the exogenous block (kept ones
        // from column `at` on, omitted ones in their places), in the reduced form the
        // instruments the same way, then the rest to `k`.
        auto put_eq = [&](const std::string& eq, const std::vector<std::string>& nm, size_t base,
                          int lead, int at, int k, bool instruments) {
            for (int c = 0; c < lead; ++c) {
                names.push_back(eq + ":" + nm[static_cast<size_t>(c)]);
                order.push_back(base + static_cast<size_t>(c));
            }
            int c = at;
            for (size_t j = 0; j <= ix_all.size(); ++j) {
                for (const auto& factor : bases) {
                    if (factor.before != static_cast<int>(j)) continue;
                    BinaryPerfectRule rule;
                    rule.col = -1;
                    rule.base_var = factor.var;
                    rule.base_level = factor.level;
                    names.push_back(eq + ":" + binary_rule_name(rule, nm, true));
                    order.push_back(kNone);
                }
                if (j == ix_all.size()) break;
                if (x_omitted[j]) {
                    names.push_back(eq + ":" + omitted_name(ix_all[j]));
                    order.push_back(kNone);
                } else {
                    names.push_back(eq + ":" + nm[static_cast<size_t>(c)]);
                    order.push_back(base + static_cast<size_t>(c++));
                }
            }
            for (size_t t = 0; instruments && t < iz_all.size(); ++t) {
                if (iz_all_omitted[t]) {
                    names.push_back(eq + ":" + omitted_name(iz_all[t]));
                    order.push_back(kNone);
                } else {
                    names.push_back(eq + ":" + nm[static_cast<size_t>(c)]);
                    order.push_back(base + static_cast<size_t>(c++));
                }
            }
            for (; c < k; ++c) {
                names.push_back(eq + ":" + nm[static_cast<size_t>(c)]);
                order.push_back(base + static_cast<size_t>(c));
            }
        };
        put_eq(y, sname, 0, ne, ne, ks, false);                         // [endog, x..., _cons]
        put_eq(endog[0], wname, static_cast<size_t>(ks), 0, 0, kw, true);  // [x..., z..., _cons]
        // Free parameters are named `/athrho2_1`, `/lnsigma2` in Stata's e(b)
        // (vs-stata bank b8ad8db9: colfullnames e(b) ... /athrho2_1 /lnsigma2).
        names.push_back("/athrho2_1");
        order.push_back(static_cast<size_t>(r.i_athrho));
        if (is_tobit) {
            names.push_back("/lnsigma1");
            order.push_back(static_cast<size_t>(r.i_lnse));
        }
        names.push_back("/lnsigma2");
        order.push_back(static_cast<size_t>(r.i_lnsv));
        json values = json::array(), gradient = json::array();
        for (size_t i : order) values.push_back(i == kNone ? 0.0 : r.theta[i]);
        for (size_t i : order)
            gradient.push_back(i == kNone || i >= r.gradient.size() ? 0.0 : r.gradient[i]);
        out["e_b"] = {{"names", names}, {"values", std::move(values)}};
        out["gradient"] = std::move(gradient);  // e(gradient), in e(b)'s column order
        // add_e_v indexes both names and V by order; names here already follow
        // the requested order, so pass the correspondingly permuted matrix.
        const auto permuted = [&](const std::vector<double>& M) {
            std::vector<double> full(order.size() * order.size());
            for (size_t c = 0; c < order.size(); ++c)
                for (size_t row = 0; row < order.size(); ++row)
                    full[row + c * order.size()] =
                        (order[row] == kNone || order[c] == kNone) ? 0.0 : M[order[row] + order[c] * np];
            return full;
        };
        const std::vector<double> fullV = permuted(V);
        add_e_v(out, names, fullV);
        out["rank"] = matrix_rank(fullV, static_cast<int>(order.size()));  // e(rank)
        if (vce == "robust" || vce == "cluster") {
            // e(V_modelbased): the inverse of the negative Hessian the sandwich wraps.
            json tmp;
            add_e_v(tmp, names, permuted(r.vcov));
            out["e_Vmb"] = std::move(tmp["e_V"]);
        }
    }
    add_warnings(out, g.warnings);
    if (esreq.active()) emit_esample(esreq, cmd, original_data, keepif, false, {g.keep, &ds}, out);
    emit(out, opt(a, "--out"));
    return 0;
}

}  // namespace

int cmd_ivprobit(const std::vector<std::string>& a) { return run_ivml(a, IvKind::Probit, "ivprobit"); }

int cmd_ivtobit(const std::vector<std::string>& a) { return run_ivml(a, IvKind::Tobit, "ivtobit"); }

}  // namespace cli
}  // namespace cecon
