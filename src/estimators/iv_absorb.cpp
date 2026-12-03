// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// cecon — the mean-shift projection of `ivregress 2sls ..., absorb()` and the
// frequency-weight row repetition of the iv fit (see iv_absorb.h).
#include "estimators/iv_absorb.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "core/collinear.h"  // collinear_keep_mask, compact_columns (absorb_precheck)
#include "core/error.h"
#include "core/linalg.h"
#include "hdfe/demean.h"

namespace cecon {

namespace {
thread_local bool g_iv_absorb_meanshift = false;

// Demean the k columns of M (n x k, column-major) by fe and add each column's
// sample mean back; with weights w, the weighted group means and the weighted mean.
void project_with_mean(double* M, int64_t n, int k, const std::vector<Factor>& fe,
                       const double* w = nullptr) {
    if (k <= 0 || n <= 0) return;
    std::vector<double> mean(static_cast<size_t>(k), 0.0);
    double sw = 0;
    if (w)
        for (int64_t i = 0; i < n; ++i) sw += w[i];
    for (int j = 0; j < k; ++j) {
        const double* c = M + static_cast<int64_t>(j) * n;
        double s = 0;
        if (w) {
            for (int64_t i = 0; i < n; ++i) s += w[i] * c[i];
            mean[static_cast<size_t>(j)] = s / sw;
        } else {
            for (int64_t i = 0; i < n; ++i) s += c[i];
            mean[static_cast<size_t>(j)] = s / static_cast<double>(n);
        }
    }
    const DemeanReport rep = demean(M, n, k, fe, w);
    if (w && !rep.converged)
        throw EngineError("no_convergence", "iv: the absorb() projection did not converge");
    for (int j = 0; j < k; ++j) {
        double* c = M + static_cast<int64_t>(j) * n;
        const double m = mean[static_cast<size_t>(j)];
        for (int64_t i = 0; i < n; ++i) c[i] += m;
    }
}
}  // namespace

IvAbsorbMeanshiftScope::IvAbsorbMeanshiftScope(bool on) : prev(g_iv_absorb_meanshift) {
    if (on) g_iv_absorb_meanshift = true;
}
IvAbsorbMeanshiftScope::~IvAbsorbMeanshiftScope() { g_iv_absorb_meanshift = prev; }

bool iv_absorb_meanshift_active() { return g_iv_absorb_meanshift; }

namespace {
thread_local IvGmmSettings g_iv_gmm;
}  // namespace
IvGmmScope::IvGmmScope(const IvGmmSettings& s) : prev(g_iv_gmm) { g_iv_gmm = s; }
IvGmmScope::~IvGmmScope() { g_iv_gmm = prev; }
const IvGmmSettings& iv_gmm_settings() { return g_iv_gmm; }

namespace {
// One block of absorb()'s projection: a factor's indicators (group means), a slope
// term's x by level (per-level regression through the origin), or the constant.
struct AbsBlock {
    const Factor* f = nullptr;
    const std::vector<double>* x = nullptr;  // slope blocks
    std::vector<double> denom;               // per level: sum w (factor) / sum w x^2 (slope)
};

std::vector<AbsBlock> abs_blocks(const IvModelData& md, const double* w, bool with_factors) {
    std::vector<AbsBlock> bl;
    const int64_t n = md.n;
    if (with_factors)
        for (const Factor& f : md.fe) {
            AbsBlock b;
            b.f = &f;
            b.denom.assign(static_cast<size_t>(f.n_levels), 0.0);
            for (int64_t i = 0; i < n; ++i)
                b.denom[static_cast<size_t>(f.codes[static_cast<size_t>(i)])] += w ? w[i] : 1.0;
            bl.push_back(std::move(b));
        }
    for (const IvAbsorbSlope& s : md.fe_slopes) {
        AbsBlock b;
        b.f = &s.group;
        b.x = &s.x;
        b.denom.assign(static_cast<size_t>(s.group.n_levels), 0.0);
        for (int64_t i = 0; i < n; ++i) {
            const double xi = s.x[static_cast<size_t>(i)];
            b.denom[static_cast<size_t>(s.group.codes[static_cast<size_t>(i)])] += (w ? w[i] : 1.0) * xi * xi;
        }
        bl.push_back(std::move(b));
    }
    return bl;
}

// v less its (weighted) projection on the span of the blocks: one pass when there is
// one block (each block's levels are orthogonal), otherwise cyclic projections until
// a sweep moves no element by more than 1e-15 of the column's scale.
void project_blocks(double* v, int64_t n, const std::vector<AbsBlock>& bl, const double* w) {
    if (bl.empty() || n <= 0) return;
    double scale = 0;
    for (int64_t i = 0; i < n; ++i) scale = std::fmax(scale, std::fabs(v[i]));
    if (!(scale > 0)) return;
    std::vector<double> num;
    const int max_sweeps = bl.size() == 1 ? 1 : 1000000;
    for (int sweep = 0; sweep < max_sweeps; ++sweep) {
        double moved = 0;
        for (const AbsBlock& b : bl) {
            num.assign(b.denom.size(), 0.0);
            for (int64_t i = 0; i < n; ++i) {
                const double wi = w ? w[i] : 1.0;
                const double xi = b.x ? (*b.x)[static_cast<size_t>(i)] : 1.0;
                num[static_cast<size_t>(b.f->codes[static_cast<size_t>(i)])] += wi * xi * v[i];
            }
            for (size_t g = 0; g < num.size(); ++g) num[g] = b.denom[g] > 0 ? num[g] / b.denom[g] : 0.0;
            for (int64_t i = 0; i < n; ++i) {
                const double xi = b.x ? (*b.x)[static_cast<size_t>(i)] : 1.0;
                const double d = xi * num[static_cast<size_t>(b.f->codes[static_cast<size_t>(i)])];
                v[i] -= d;
                moved = std::fmax(moved, std::fabs(d));
            }
        }
        if (bl.size() == 1 || moved <= 1e-15 * scale) return;
    }
    throw EngineError("no_convergence", "iv: the absorb() projection did not converge");
}

// The categorical variable of an absorb() term: a factor term's own name, a slope term's
// factor parts (its `c.` parts left out), empty for a bare `c.x`.
std::string absorb_factor_key(const std::string& term) {
    std::string key;
    size_t b = 0;
    while (b <= term.size()) {
        size_t e = term.find('#', b);
        if (e == std::string::npos) e = term.size();
        const std::string part = term.substr(b, e - b);
        if (part.rfind("c.", 0) != 0) key += (key.empty() ? "" : "#") + part;
        b = e + 1;
    }
    return key;
}

// The connected components of the bipartite graph whose vertices are the levels of a
// and of b and whose edges are the observed (a, b) combinations.
int level_graph_components(const Factor& a, const Factor& b, int64_t n) {
    std::vector<int> parent(static_cast<size_t>(a.n_levels + b.n_levels));
    for (size_t v = 0; v < parent.size(); ++v) parent[v] = static_cast<int>(v);
    auto find = [&parent](int v) {
        while (parent[static_cast<size_t>(v)] != v) {
            parent[static_cast<size_t>(v)] = parent[static_cast<size_t>(parent[static_cast<size_t>(v)])];
            v = parent[static_cast<size_t>(v)];
        }
        return v;
    };
    for (int64_t i = 0; i < n; ++i) {
        const int u = find(a.codes[static_cast<size_t>(i)]);
        const int v = find(a.n_levels + b.codes[static_cast<size_t>(i)]);
        if (u != v) parent[static_cast<size_t>(u)] = v;
    }
    int comps = 0;
    for (size_t v = 0; v < parent.size(); ++v) comps += find(static_cast<int>(v)) == static_cast<int>(v) ? 1 : 0;
    return comps;
}

// The absorbed degrees of freedom of each term, as Stata's absorb code (_hdfe_map.mata)
// counts them. By default the terms are taken as independent: a factor its levels - 1
// (the constant), a slope term `c.x#cat` the levels of its factor part, a bare `c.x`
// one. Under `dfabsorb` only the categorical variables are netted, and only when the
// terms involve two or more distinct ones (a slope term's factor part counts among
// them): the slope terms keep the default count and post no singletons, the factors
// take the adjusted count. The adjustment itself is a compiled routine of Stata's; the
// manual ([R] areg, dfabsorb) describes it as a level graph per pair of absorbed
// variables, m1 + m2 - k estimable effects for k components, so of two factor terms
// the first (in the order its variable first appears among the terms) keeps levels - 1
// and the second takes levels - k. Three or more categorical variables, or two of which
// one appears only inside a slope term, are not covered by that description (the
// per-variable split of the pairwise counts is not documented): refused by name.
void absorbed_dof(IvModelData& md, bool dfabs) {
    md.dof_absorbed_each.clear();
    for (const Factor& f : md.fe) md.dof_absorbed_each.push_back(f.n_levels - 1);
    for (IvAbsorbSlope& s : md.fe_slopes) {
        s.dof = s.group.n_levels;
        s.no_singletons = false;
    }
    if (!dfabs) return;
    std::vector<std::string> fkeys;  // in order of first appearance among the terms
    for (const std::string& t : md.absorb_term_order) {
        const std::string k = absorb_factor_key(t);
        if (!k.empty() && std::find(fkeys.begin(), fkeys.end(), k) == fkeys.end()) fkeys.push_back(k);
    }
    if (fkeys.size() <= 1) return;
    std::vector<size_t> main;  // md.fe index of each categorical variable's own term
    for (const std::string& k : fkeys) {
        size_t j = 0;
        while (j < md.fe.size() && md.fe[j].name != k) ++j;
        if (j == md.fe.size() || fkeys.size() > 2)
            throw EngineError("unsupported",
                              "iv: dfabsorb with three or more absorbed categorical variables, or with a "
                              "categorical variable absorbed only through a slope term, is not implemented "
                              "(Stata's split of the pairwise degrees of freedom is not documented)");
        main.push_back(j);
    }
    md.dof_absorbed_each[main[1]] =
        md.fe[main[1]].n_levels - level_graph_components(md.fe[main[0]], md.fe[main[1]], md.n);
    for (IvAbsorbSlope& s : md.fe_slopes) s.no_singletons = true;
}

// Relative size below which a column counts as collinear: the tolerance of the
// forward collinearity pass (collinear_keep_mask) the categorical paths use.
constexpr double kAbsorbCollinTol = 1e-7;

double wdot(const double* a, const double* b, int64_t n, const double* w) {
    double s = 0;
    for (int64_t i = 0; i < n; ++i) s += (w ? w[i] : 1.0) * a[i] * b[i];
    return s;
}

double wmean(const double* a, int64_t n, const double* w) {
    double s = 0, sw = 0;
    for (int64_t i = 0; i < n; ++i) {
        s += (w ? w[i] : 1.0) * a[i];
        sw += w ? w[i] : 1.0;
    }
    return s / sw;
}

// v less its (weighted) projection on the orthonormal vectors Q, twice.
void orth_out(std::vector<double>& v, const std::vector<std::vector<double>>& Q, const double* w) {
    const int64_t n = static_cast<int64_t>(v.size());
    for (int pass = 0; pass < 2; ++pass)
        for (const auto& q : Q) {
            const double d = wdot(q.data(), v.data(), n, w);
            for (int64_t i = 0; i < n; ++i) v[static_cast<size_t>(i)] -= d * q[static_cast<size_t>(i)];
        }
}

// ivregress's absorb() check after the projection (Stata's ivregress_absorb runs
// _rmcoll on each block of projected, mean-shifted variables with the constant): in
// each block (endogenous, exogenous, excluded instruments) a column whose residual
// on the absorbed terms and the constant, less its projection on the block's earlier
// kept residuals, is below kAbsorbCollinTol of the column's own (weighted, centred)
// size is omitted "because of collinearity with the absorb variable(s)". The size is
// the column's before the projection, so a column the absorbed terms annihilate --
// whatever is left of it is rounding -- is recognised. A column already collinear
// before the projection (constant, or in the span of the block's earlier columns:
// Stata's own collinearity check, which runs before absorb()) is omitted as plainly
// collinear. Columns, names and counts of md shrink to the kept ones.
// raw0: the block's columns before the projection; resid: M x for a projected column.
template <class Resid>
void absorb_collin_block(std::vector<double>& M, std::vector<double> raw0, int& k,
                         std::vector<std::string>& names, char block, IvModelData& md,
                         const Resid& resid) {
    const int64_t n = md.n;
    if (k <= 0) return;
    const double* w = md.weights.empty() ? nullptr : md.weights.data();
    if (static_cast<int>(names.size()) != k) {
        names.clear();
        for (int j = 0; j < k; ++j) names.push_back(std::string(1, block) + std::to_string(j + 1));
    }
    std::vector<std::vector<double>> Qu, Qp;
    std::vector<char> keep(static_cast<size_t>(k), 1);
    for (int j = 0; j < k; ++j) {
        double* x0 = raw0.data() + static_cast<int64_t>(j) * n;
        const double raw = std::sqrt(wdot(x0, x0, n, w));
        const double m = wmean(x0, n, w);
        std::vector<double> u(x0, x0 + n);
        for (double& v : u) v -= m;
        const double ref = std::sqrt(wdot(u.data(), u.data(), n, w));
        bool regular = !(raw > 0) || ref <= kAbsorbCollinTol * raw;
        bool absorbed = false;
        if (!regular) {
            orth_out(u, Qu, w);
            const double nu = std::sqrt(wdot(u.data(), u.data(), n, w));
            regular = nu <= kAbsorbCollinTol * ref;
            if (!regular) {
                std::vector<double> p = resid(M.data() + static_cast<int64_t>(j) * n);
                orth_out(p, Qp, w);
                const double np = std::sqrt(wdot(p.data(), p.data(), n, w));
                absorbed = np <= kAbsorbCollinTol * ref;
                if (!absorbed) {
                    for (double& v : u) v /= nu;
                    for (double& v : p) v /= np;
                    Qu.push_back(std::move(u));
                    Qp.push_back(std::move(p));
                }
            }
        }
        if (regular || absorbed) {
            keep[static_cast<size_t>(j)] = 0;
            md.absorb_omitted.push_back({names[static_cast<size_t>(j)], block, absorbed});
        }
    }
    (void)compact_columns(M, n, k, names, keep);
}

// ivregress's own collinearity check, which runs on the variables as given before
// absorb() projects anything (ivregress_check2collin), and the identification check
// after it. With the constant partialled out (columns centred at their weighted means,
// rows scaled by sqrt(w)): an exogenous regressor in the span of the instrumented ones
// and the earlier exogenous ones is omitted (its row `o.name`); an excluded instrument
// in the span of the earlier instruments is omitted and stays in the list as `o.name`
// (block 'z'); one in the span of [instrumented, exogenous] (exogenous only under
// `perfect`) and the earlier instruments leaves the list (block 'r'). Each is noted
// "omitted because of collinearity". Fewer instruments than instrumented regressors left
// is r(481). Columns, names and counts of md shrink to the kept ones.
void absorb_precheck(IvModelData& md, const double* w, bool perfect) {
    const int64_t n = md.n;
    auto centred = [&](const std::vector<const double*>& cols) {
        const int k = static_cast<int>(cols.size());
        std::vector<double> D(static_cast<size_t>(n) * static_cast<size_t>(std::max(k, 0)));
        for (int j = 0; j < k; ++j) {
            double* c = D.data() + static_cast<int64_t>(j) * n;
            std::copy(cols[static_cast<size_t>(j)], cols[static_cast<size_t>(j)] + n, c);
            for (int pass = 0; pass < 2; ++pass) {
                const double m = wmean(c, n, w);
                for (int64_t i = 0; i < n; ++i) c[i] -= m;
            }
            if (w)
                for (int64_t i = 0; i < n; ++i) c[i] *= std::sqrt(w[i]);
        }
        return D;
    };
    auto label = [](std::vector<std::string>& names, int k, char b) {
        if (static_cast<int>(names.size()) != k) {
            names.clear();
            for (int j = 0; j < k; ++j) names.push_back(std::string(1, b) + std::to_string(j + 1));
        }
    };
    label(md.exog_names, md.kexog, 'x');
    label(md.inst_names, md.kinst, 'z');
    // [instrumented, exogenous]: the exogenous ones the sweep leaves out, when every
    // instrumented regressor stays
    if (md.kexog > 0) {
        std::vector<const double*> cols;
        for (int j = 0; j < md.kendog; ++j) cols.push_back(md.Xendog.data() + static_cast<int64_t>(j) * n);
        for (int j = 0; j < md.kexog; ++j) cols.push_back(md.Xexog.data() + static_cast<int64_t>(j) * n);
        const std::vector<double> B = centred(cols);
        const std::vector<char> keepB = collinear_keep_mask(B.data(), n, md.kendog + md.kexog);
        bool endogFull = true;
        for (int j = 0; j < md.kendog; ++j) endogFull = endogFull && keepB[static_cast<size_t>(j)];
        std::vector<char> keep(keepB.begin() + md.kendog, keepB.end());
        if (endogFull && std::find(keep.begin(), keep.end(), 0) != keep.end()) {
            for (int j = 0; j < md.kexog; ++j)
                if (!keep[static_cast<size_t>(j)]) md.absorb_omitted.push_back({md.exog_names[static_cast<size_t>(j)], 'x', false});
            (void)compact_columns(md.Xexog, n, md.kexog, md.exog_names, keep);
        }
    }
    if (md.kinst > 0) {
        // among the instruments themselves
        std::vector<const double*> icols;
        for (int j = 0; j < md.kinst; ++j) icols.push_back(md.Zinst.data() + static_cast<int64_t>(j) * n);
        const std::vector<double> I = centred(icols);
        const std::vector<char> keepI = collinear_keep_mask(I.data(), n, md.kinst);
        for (int j = 0; j < md.kinst; ++j)
            if (!keepI[static_cast<size_t>(j)]) md.absorb_omitted.push_back({md.inst_names[static_cast<size_t>(j)], 'z', false});
        (void)compact_columns(md.Zinst, n, md.kinst, md.inst_names, keepI);
    }
    if (md.kinst > 0 && md.kendog + md.kexog > 0) {
        // against the regressors
        const int ke = perfect ? 0 : md.kendog;
        std::vector<const double*> cols;
        for (int j = 0; j < ke; ++j) cols.push_back(md.Xendog.data() + static_cast<int64_t>(j) * n);
        for (int j = 0; j < md.kexog; ++j) cols.push_back(md.Xexog.data() + static_cast<int64_t>(j) * n);
        const int ka = static_cast<int>(cols.size());
        for (int j = 0; j < md.kinst; ++j) cols.push_back(md.Zinst.data() + static_cast<int64_t>(j) * n);
        const std::vector<double> A = centred(cols);
        const std::vector<char> keepA = collinear_keep_mask(A.data(), n, ka + md.kinst);
        bool aFull = true;
        for (int j = 0; j < ka; ++j) aFull = aFull && keepA[static_cast<size_t>(j)];
        std::vector<char> keep(keepA.begin() + ka, keepA.end());
        if (aFull && std::find(keep.begin(), keep.end(), 0) != keep.end()) {
            for (int j = 0; j < md.kinst; ++j)
                if (!keep[static_cast<size_t>(j)]) md.absorb_omitted.push_back({md.inst_names[static_cast<size_t>(j)], 'r', false});
            (void)compact_columns(md.Zinst, n, md.kinst, md.inst_names, keep);
        }
    }
    if (md.kinst < md.kendog)
        throw EngineError("iv_not_identified",
                          "equation not identified; must have at least as many instruments not in the "
                          "regression as there are instrumented variables");
}
}  // namespace

void iv_absorb_meanshift(IvModelData& md) {
    if (md.fe.empty() && md.fe_slopes.empty()) return;
    const int64_t n = md.n;
    const double* w = md.weights.empty() ? nullptr : md.weights.data();
    if (w) {
        double sw = 0;
        for (int64_t i = 0; i < n; ++i) {
            if (w[i] < 0)
                throw EngineError("unsupported", "iv: negative [iweight=] values are not implemented");
            sw += w[i];
        }
        if (!(sw > 0)) throw EngineError("bad_input", "iv: the weights sum to zero");
    }
    md.absorb_omitted.clear();
    md.absorb_full_names.assign(1, "(intercept)");
    for (const auto& s : md.exog_names) md.absorb_full_names.push_back(s);
    for (const auto& s : md.endog_names) md.absorb_full_names.push_back(s);
    // ivregress's collinearity and identification checks, before absorb() (Stata's order)
    absorb_precheck(md, w, iv_gmm_settings().inst_collin_perfect);
    // The columns before the projection, for the collinearity check that follows it.
    const std::vector<double> raw_endog = md.Xendog, raw_exog = md.Xexog, raw_inst = md.Zinst;
    // Slope terms with no categorical term beside them: Stata's absorb code then absorbs
    // the constant with them (so that the mean of the fitted values is the depvar's) and
    // adds each column's (weighted) mean back, as under absorbed factors. The projection
    // on [slope terms, constant] is M_S less the part along ctil = M_S 1 (M_S: the
    // projection off the slope terms). When the slope terms span the constant themselves
    // (`cat#c.one`), ctil vanishes and M_S is the whole projection.
    std::vector<double> ctil;
    if (md.fe.empty()) {
        ctil.assign(static_cast<size_t>(n), 1.0);
        project_blocks(ctil.data(), n, abs_blocks(md, w, false), w);
        double sw = 0;
        for (int64_t i = 0; i < n; ++i) sw += w ? w[i] : 1.0;
        if (std::sqrt(wdot(ctil.data(), ctil.data(), n, w)) <= kAbsorbCollinTol * std::sqrt(sw)) ctil.clear();
    }
    if (md.fe_slopes.empty()) {
        project_with_mean(md.y.data(), n, 1, md.fe, w);
        project_with_mean(md.Xexog.data(), n, md.kexog, md.fe, w);
        project_with_mean(md.Xendog.data(), n, md.kendog, md.fe, w);
        project_with_mean(md.Zinst.data(), n, md.kinst, md.fe, w);
    } else {
        // Slope terms (with or without factors): every column is projected on all the
        // terms (and the constant, ctil) and its (weighted) mean added back, as for
        // factors alone.
        const std::vector<AbsBlock> bl = abs_blocks(md, w, true);
        double sw = 0;
        for (int64_t i = 0; i < n; ++i) sw += w ? w[i] : 1.0;
        const double cc = ctil.empty() ? 0.0 : wdot(ctil.data(), ctil.data(), n, w);
        auto pm = [&](std::vector<double>& M, int k) {
            for (int j = 0; j < k; ++j) {
                double* c = M.data() + static_cast<int64_t>(j) * n;
                double s = 0;
                for (int64_t i = 0; i < n; ++i) s += (w ? w[i] : 1.0) * c[i];
                project_blocks(c, n, bl, w);
                if (!ctil.empty()) {
                    const double b = wdot(ctil.data(), c, n, w) / cc;
                    for (int64_t i = 0; i < n; ++i) c[i] -= b * ctil[static_cast<size_t>(i)];
                }
                for (int64_t i = 0; i < n; ++i) c[i] += s / sw;
            }
        };
        pm(md.y, 1);
        pm(md.Xexog, md.kexog);
        pm(md.Xendog, md.kendog);
        pm(md.Zinst, md.kinst);
    }

    // The residual of a projected column on the absorbed terms and the constant: the
    // column less its (weighted) mean.
    auto resid = [&](const double* c) {
        std::vector<double> r(c, c + n);
        const double m = wmean(c, n, w);
        for (double& v : r) v -= m;
        return r;
    };
    absorb_collin_block(md.Xendog, raw_endog, md.kendog, md.endog_names, 'n', md, resid);
    absorb_collin_block(md.Xexog, raw_exog, md.kexog, md.exog_names, 'x', md, resid);
    absorb_collin_block(md.Zinst, raw_inst, md.kinst, md.inst_names, 'z', md, resid);
    // Stata checks identification before absorb() only (above); an instrument the
    // absorbed terms then take can leave fewer instruments than instrumented regressors,
    // and Stata goes on to a rank-deficient fit in which its pivoted QR zeroes a
    // coefficient. That fit is not implemented: refused by name.
    if (md.kinst < md.kendog)
        throw EngineError("iv_absorb_underidentified",
                          "iv: absorb() leaves fewer excluded instruments than instrumented regressors; "
                          "the rank-deficient fit that follows is not implemented");

    // The intercept goes first among the exogenous columns, where build_iv_model
    // puts it for a model without absorbed effects.
    std::vector<double> X(static_cast<size_t>(n) * static_cast<size_t>(md.kexog + 1));
    std::fill(X.begin(), X.begin() + n, 1.0);
    std::copy(md.Xexog.begin(), md.Xexog.end(), X.begin() + n);
    md.Xexog = std::move(X);
    md.exog_names.insert(md.exog_names.begin(), "(intercept)");
    md.kexog += 1;
    md.has_intercept = true;
    md.no_constant = false;

    absorbed_dof(md, iv_gmm_settings().absorb_dfabsorb);
    int dfa = 0;
    for (int d : md.dof_absorbed_each) dfa += d;
    for (const IvAbsorbSlope& s : md.fe_slopes) dfa += s.dof;
    md.dof_absorbed = dfa;
    md.fe_meanshifted = std::move(md.fe);
    md.fe.clear();
}

void iv_hac_bartlett(const IvModelData& md, IvResult& r, const std::vector<double>& time,
                     double delta, int lag) {
    const int64_t n = md.n;
    const int kexog = md.kexog, kendog = md.kendog, kinst = md.kinst;
    const int k = kexog + kendog, kw = kexog + kinst;
    if (static_cast<int64_t>(time.size()) != n || static_cast<int>(r.beta.size()) != k ||
        static_cast<int>(r.names.size()) != k || !md.fe.empty() || !md.weights.empty())
        throw EngineError("bad_input", "iv: --hac-lag needs an unweighted fit without absorbed effects");
    // W = [exog, excluded], Xhat = [exog, P_W endog], X = [exog, endog] (r's order)
    std::vector<double> W(static_cast<size_t>(n) * kw);
    std::copy(md.Xexog.begin(), md.Xexog.end(), W.begin());
    std::copy(md.Zinst.begin(), md.Zinst.end(), W.begin() + static_cast<int64_t>(kexog) * n);
    std::vector<double> WtWi(static_cast<size_t>(kw) * kw);
    la::xtx(W.data(), n, kw, WtWi.data());
    if (la::spd_inverse(WtWi.data(), kw) != 0)
        throw EngineError("collinear", "iv: W'W not positive-definite (HAC)");
    std::vector<double> Xhat(static_cast<size_t>(n) * k), X(static_cast<size_t>(n) * k);
    std::copy(md.Xexog.begin(), md.Xexog.end(), Xhat.begin());
    std::copy(md.Xexog.begin(), md.Xexog.end(), X.begin());
    std::vector<double> wv(kw), g(kw);
    for (int j = 0; j < kendog; ++j) {
        const double* xe = md.endog(j);
        std::copy(xe, xe + n, X.begin() + static_cast<int64_t>(kexog + j) * n);
        la::xtv(W.data(), n, kw, xe, wv.data());
        la::matvec(WtWi.data(), kw, wv.data(), g.data());
        la::mat_vec(W.data(), n, kw, g.data(), Xhat.data() + static_cast<int64_t>(kexog + j) * n);
    }
    std::vector<double> e(static_cast<size_t>(n));
    la::residual(X.data(), n, k, r.beta.data(), md.y.data(), e.data());
    // scores, rows in time order
    std::vector<int64_t> ord(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i) ord[static_cast<size_t>(i)] = i;
    std::stable_sort(ord.begin(), ord.end(), [&](int64_t a, int64_t b) {
        return time[static_cast<size_t>(a)] < time[static_cast<size_t>(b)];
    });
    std::vector<double> s(static_cast<size_t>(n) * k), tt(static_cast<size_t>(n));
    for (int64_t q = 0; q < n; ++q) {
        const int64_t i = ord[static_cast<size_t>(q)];
        tt[static_cast<size_t>(q)] = time[static_cast<size_t>(i)];
        for (int c = 0; c < k; ++c)
            s[static_cast<size_t>(q) * k + c] = Xhat[static_cast<size_t>(c) * n + i] * e[static_cast<size_t>(i)];
    }
    std::vector<double> Om(static_cast<size_t>(k) * k, 0.0);
    auto addOuter = [&](int64_t a, int64_t b, double w) {
        for (int p = 0; p < k; ++p)
            for (int q2 = 0; q2 < k; ++q2)
                Om[static_cast<size_t>(p) * k + q2] +=
                    w * s[static_cast<size_t>(a) * k + p] * s[static_cast<size_t>(b) * k + q2];
    };
    for (int64_t q = 0; q < n; ++q) addOuter(q, q, 1.0);
    for (int j = 1; j <= lag; ++j) {
        const double w = 1.0 - static_cast<double>(j) / static_cast<double>(lag + 1);
        for (int64_t q = 0; q < n; ++q)
            for (int64_t p = q - 1; p >= 0 && p >= q - j; --p) {
                const double d = (tt[static_cast<size_t>(q)] - tt[static_cast<size_t>(p)]) / delta;
                if (std::fabs(d - j) < 1e-9) {
                    addOuter(q, p, w);
                    addOuter(p, q, w);
                }
            }
    }
    std::vector<double> B(static_cast<size_t>(k) * k);
    la::xtx(Xhat.data(), n, k, B.data());
    if (la::spd_inverse(B.data(), k) != 0)
        throw EngineError("collinear", "iv: Xhat'Xhat not positive-definite (HAC)");
    std::vector<double> V(static_cast<size_t>(k) * k), T(static_cast<size_t>(k) * k);
    la::sandwich(B.data(), Om.data(), k, 1.0, V.data(), T.data());
    r.vcov_matrix = V;
    r.vcov_modelbased = B;  // e(V_modelbased): the unscaled bread (bank 27a82094)
    r.se.assign(static_cast<size_t>(k), 0.0);
    for (int c = 0; c < k; ++c) r.se[static_cast<size_t>(c)] = std::sqrt(std::max(0.0, V[static_cast<size_t>(c) * k + c]));
    r.vcov_type = "hac";
    // the model chi2 of the slopes on this V
    std::vector<int> sl;
    for (int c = 0; c < k; ++c)
        if (r.names[static_cast<size_t>(c)] != "(intercept)") sl.push_back(c);
    const int ks = static_cast<int>(sl.size());
    r.chi2 = std::numeric_limits<double>::quiet_NaN();
    if (ks > 0) {
        std::vector<double> Vs(static_cast<size_t>(ks) * ks), bs(static_cast<size_t>(ks)), t(static_cast<size_t>(ks));
        for (int a = 0; a < ks; ++a) {
            bs[static_cast<size_t>(a)] = r.beta[static_cast<size_t>(sl[a])];
            for (int b = 0; b < ks; ++b)
                Vs[static_cast<size_t>(a) + static_cast<size_t>(b) * ks] =
                    V[static_cast<size_t>(sl[a]) + static_cast<size_t>(sl[b]) * k];
        }
        if (la::spd_inverse(Vs.data(), ks) == 0) {
            la::matvec(Vs.data(), ks, bs.data(), t.data());
            double c2 = 0;
            for (int a = 0; a < ks; ++a) c2 += bs[static_cast<size_t>(a)] * t[static_cast<size_t>(a)];
            r.chi2 = c2;
            r.chi2_df = ks;
        }
    }
}

}  // namespace cecon
