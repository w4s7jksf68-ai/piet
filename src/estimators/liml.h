// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// cecon — LIML / Fuller k-class IV estimator, matching Stata `ivregress liml`.
// k-class: β_κ = {X'(I−κM_Z)X}^{-1} X'(I−κM_Z)y, X=[endog, exog incl const],
// M_Z=I−Z(Z'Z)^{-1}Z' (Z=all instruments). κ_LIML = min generalized eigenvalue of
// Ỹ'M_X1 Ỹ v = κ Ỹ'M_Z Ỹ v, Ỹ=[y, endog], M_X1 annihilator of the included exog.
// Fuller(α): κ = κ_LIML − α/(N−L), L = #instruments. κ=1 ⇒ 2SLS. VCE = σ̂²·bread.
#pragma once
#include <cmath>
#include <vector>

#include "core/linalg.h"

namespace cecon {

struct LimlResult {
    std::vector<double> beta, se, vcov;
    // {X'(I-κM_Z)X}^-1, unscaled: ivregress liml's e(V_modelbased) under a robust or
    // cluster VCE (the iid V times N/rss, before any `small` rescale).
    std::vector<double> bread;
    double kappa = 0, sigma2 = 0;
    int64_t n = 0;
    double dof_r = 0;
    bool ok = false;
};

namespace liml {
// out(k x k) = A' B^{-1} A where A is (m x k), B^{-1} given (m x m). Returns A'B⁻¹A.
inline std::vector<double> quad(const std::vector<double>& A, int64_t m, int k,
                                const std::vector<double>& Binv) {
    // T = B^{-1} A  (m x k)
    std::vector<double> T(static_cast<size_t>(m) * k, 0.0);
    for (int c = 0; c < k; ++c)
        for (int64_t i = 0; i < m; ++i) {
            double s = 0;
            for (int64_t j = 0; j < m; ++j) s += Binv[static_cast<size_t>(j) * m + i] * A[static_cast<int64_t>(c) * m + j];
            T[static_cast<int64_t>(c) * m + i] = s;
        }
    std::vector<double> out(static_cast<size_t>(k) * k, 0.0);
    for (int a = 0; a < k; ++a)
        for (int b = 0; b < k; ++b) {
            double s = 0;
            for (int64_t i = 0; i < m; ++i) s += A[static_cast<int64_t>(a) * m + i] * T[static_cast<int64_t>(b) * m + i];
            out[static_cast<size_t>(a) * k + b] = s;
        }
    return out;
}

// Least-squares residuals of the kv columns of V (n x kv, col-major) on the kr columns
// of R (n x kr), written to out (n x kv). The projection is taken twice — the second
// pass removes what rounding left of R's span in the first residual (one step of
// iterative refinement) — so the residuals carry close to machine precision even when
// R'R is moderately ill-conditioned. kr == 0 copies V. false when R'R is singular.
inline bool ls_resid(const std::vector<double>& R, int64_t n, int kr, const double* V, int kv,
                     std::vector<double>& out) {
    out.assign(V, V + static_cast<int64_t>(kv) * n);
    if (kr == 0) return true;
    std::vector<double> G(static_cast<size_t>(kr) * kr);
    la::xtx(R.data(), n, kr, G.data());
    if (la::spd_inverse(G.data(), kr) != 0) return false;
    std::vector<double> rv(kr), b(kr);
    for (int pass = 0; pass < 2; ++pass)
        for (int c = 0; c < kv; ++c) {
            double* col = out.data() + static_cast<int64_t>(c) * n;
            la::xtv(R.data(), n, kr, col, rv.data());
            la::matvec(G.data(), kr, rv.data(), b.data());
            for (int64_t i = 0; i < n; ++i) {
                double f = 0;
                for (int j = 0; j < kr; ++j) f += R[static_cast<int64_t>(j) * n + i] * b[j];
                col[i] -= f;
            }
        }
    return true;
}

// Index of a column of X1 (n x kx1) that is identically 1, or -1.
inline int constant_column(const std::vector<double>& X1, int64_t n, int kx1) {
    for (int c = 0; c < kx1; ++c) {
        bool one = n > 0;
        for (int64_t i = 0; i < n && one; ++i) one = X1[static_cast<int64_t>(c) * n + i] == 1.0;
        if (one) return c;
    }
    return -1;
}
}  // namespace liml

// y (n); Y = endogenous (p, col-major); X1 = included exogenous incl. constant (kx1);
// Z2 = excluded instruments (m). small => sigma2 = ESS/(N-k) and t-inference.
// fuller_alpha = 0 for plain LIML; >0 for Fuller(alpha). Set kappa_override>=0 to
// force a k-class value (e.g. 1.0 = 2SLS) instead of computing LIML.
// Weights (ivregress liml [aw pw fw iw]): `wts` (n, positive) are the weights as
// ivregress uses them -- aweights and pweights rescaled to sum to n, frequency and
// importance weights raw -- and `capn` is e(N) (n, or int(sum(w) + .5) for fw/iw).
// Every cross-product is then the weighted one (Stata's quadcross(data, w, data)),
// the centring uses the weighted means, rss = sum w e^2, sigma2 = rss / capn (small:
// capn - k), and the robust meat sums w^2 (z e)(z e)' -- w (z e)(z e)' under
// `fweights` -- and the cluster meat (sum_g w z e)(sum_g w z e)'.
inline LimlResult liml_fit(const std::vector<double>& y, int64_t n,
                           const std::vector<double>& Y, int p,
                           const std::vector<double>& X1, int kx1,
                           const std::vector<double>& Z2, int m,
                           bool small, double fuller_alpha = 0.0,
                           double kappa_override = -1.0, int vce = 0,
                           const std::vector<int32_t>* cluster_codes = nullptr,
                           int n_clusters = 0, const std::vector<double>* wts = nullptr,
                           double capn = 0.0, bool fweights = false) {
    LimlResult r;
    r.n = n;
    int kZ = kx1 + m;          // full instrument set Z = [X1, Z2]
    int kx = p + kx1;          // regressors X = [endog, X1]
    int ky = 1 + p;            // Ỹ = [y, endog]
    const bool weighted = wts != nullptr && static_cast<int64_t>(wts->size()) == n;
    std::vector<double> sq;    // sqrt(w): the row scale that makes each cross-product weighted
    double sw = static_cast<double>(n);
    const double Ncap = weighted ? capn : static_cast<double>(n);
    if (weighted) {
        sq.resize(static_cast<size_t>(n));
        sw = 0;
        for (int64_t i = 0; i < n; ++i) {
            const double w = (*wts)[static_cast<size_t>(i)];
            if (!(w > 0)) return r;
            sq[static_cast<size_t>(i)] = std::sqrt(w);
            sw += w;
        }
        if (!(Ncap > 0)) return r;
    }
    // assemble Z, X, Ytil (col-major)
    std::vector<double> Z(static_cast<size_t>(n) * kZ), X(static_cast<size_t>(n) * kx),
        Yt(static_cast<size_t>(n) * ky);
    std::copy(X1.begin(), X1.end(), Z.begin());
    std::copy(Z2.begin(), Z2.end(), Z.begin() + static_cast<int64_t>(kx1) * n);
    std::copy(Y.begin(), Y.end(), X.begin());
    std::copy(X1.begin(), X1.end(), X.begin() + static_cast<int64_t>(p) * n);
    std::copy(y.begin(), y.end(), Yt.begin());
    std::copy(Y.begin(), Y.end(), Yt.begin() + n);
    // Xr: the regressors unscaled (residuals); Z, X, Yt carry sqrt(w) when weighted.
    std::vector<double> Xu;
    if (weighted) {
        Xu = X;
        auto scale = [&](std::vector<double>& M, int k) {
            for (int c = 0; c < k; ++c)
                for (int64_t i = 0; i < n; ++i) M[static_cast<int64_t>(c) * n + i] *= sq[static_cast<size_t>(i)];
        };
        scale(Z, kZ);
        scale(X, kx);
        scale(Yt, ky);
    }
    const std::vector<double>& Xr = weighted ? Xu : X;
    std::vector<double> X1w;  // X1 scaled (the uncentred cross-products)
    if (weighted) {
        X1w = X1;
        for (int c = 0; c < kx1; ++c)
            for (int64_t i = 0; i < n; ++i) X1w[static_cast<int64_t>(c) * n + i] *= sq[static_cast<size_t>(i)];
    }
    const std::vector<double>& X1s = weighted ? X1w : X1;

    auto xtx_inv = [&](const std::vector<double>& M, int kk) {
        std::vector<double> G(static_cast<size_t>(kk) * kk);
        la::xtx(M.data(), n, kk, G.data());
        if (la::spd_inverse(G.data(), kk) != 0) return std::vector<double>();
        return G;
    };
    // M_Z and M_X1 cross-products for the eigenproblem
    std::vector<double> ZtZi = xtx_inv(Z, kZ), X1tX1i = xtx_inv(X1s, kx1);
    if (ZtZi.empty() || X1tX1i.empty()) return r;
    // YtY (ky x ky), YtZ (ky x kZ), YtX1 (ky x kx1)
    auto cross = [&](const std::vector<double>& Am, int ka, const std::vector<double>& Bm, int kb) {
        std::vector<double> C(static_cast<size_t>(ka) * kb, 0.0);
        for (int a = 0; a < ka; ++a)
            for (int b = 0; b < kb; ++b) {
                double s = 0;
                for (int64_t i = 0; i < n; ++i) s += Am[static_cast<int64_t>(a) * n + i] * Bm[static_cast<int64_t>(b) * n + i];
                C[static_cast<size_t>(a) * kb + b] = s;
            }
        return C;
    };
    std::vector<double> YtY = cross(Yt, ky, Yt, ky);
    std::vector<double> YtZ = cross(Yt, ky, Z, kZ);    // ky x kZ
    std::vector<double> YtX1 = cross(Yt, ky, X1s, kx1); // ky x kx1
    // A = Ỹ'M_X1 Ỹ = YtY - YtX1 (X1'X1)^-1 X1'Ỹ ;  B = Ỹ'M_Z Ỹ = YtY - YtZ(Z'Z)^-1 Z'Ỹ
    // (YtX1)' is kx1 x ky; reuse liml::quad with A-arg laid out m x k.
    auto proj_term = [&](const std::vector<double>& YtW, int kw, const std::vector<double>& WtWi) {
        // returns YtW (WtW)^-1 (YtW)'  (ky x ky). Build A2 = (YtW)' as (kw x ky)
        std::vector<double> A2(static_cast<size_t>(kw) * ky);
        for (int a = 0; a < ky; ++a)
            for (int w = 0; w < kw; ++w) A2[static_cast<int64_t>(a) * kw + w] = YtW[static_cast<size_t>(a) * kw + w];
        return liml::quad(A2, kw, ky, WtWi);  // (ky x ky) = A2' WtWi A2 = YtW WtWi YtW'
    };
    std::vector<double> A(static_cast<size_t>(ky) * ky), B(static_cast<size_t>(ky) * ky);
    {
        std::vector<double> px1 = proj_term(YtX1, kx1, X1tX1i);
        std::vector<double> pz = proj_term(YtZ, kZ, ZtZi);
        for (int i = 0; i < ky * ky; ++i) { A[i] = YtY[i] - px1[i]; B[i] = YtY[i] - pz[i]; }
    }
    // With a constant among the included exogenous columns (cmd_liml always has one) the
    // whole k-class problem is solved on mean-centred columns from explicit residual
    // vectors: A = (M_X1 Ỹ)'(M_X1 Ỹ), B = (M_Z Ỹ)'(M_Z Ỹ), and below
    // X'(I-κM_Z)X = Xc'Xc - κ E'E with E = M_Z X. The raw cross-product form above
    // subtracts nearly equal sums of squares of uncentred data and loses about nine
    // digits on data such as auto.dta (`ivregress liml price weight (mpg = length turn)`:
    // e(b)[1,1] off by 8e-10 against an exact rational computation; this form, 1e-13).
    const int ci = liml::constant_column(X1, n, kx1);
    const int kc = kx - 1;  // regressors less the constant
    std::vector<double> Xc, yc, E, u0, xbar;
    double ybar = 0;
    bool centered = false;
    if (ci >= 0) {
        // Weighted: the weighted means, and each centred value carries sqrt(w), so the
        // residual vectors and their dot products below are the weighted ones.
        auto mean = [&](const double* v) {
            if (!weighted) return la::sum(v, n) / static_cast<double>(n);
            double s = 0;
            for (int64_t i = 0; i < n; ++i) s += (*wts)[static_cast<size_t>(i)] * v[i];
            return s / sw;
        };
        auto centre = [&](const double* v, std::vector<double>& to) {
            const double mu = mean(v);
            if (weighted)
                for (int64_t i = 0; i < n; ++i) to.push_back((v[i] - mu) * sq[static_cast<size_t>(i)]);
            else
                for (int64_t i = 0; i < n; ++i) to.push_back(v[i] - mu);
            return mu;
        };
        // Xc = [Y, X1 without the constant], Zc = [X1 without the constant, Z2], centred.
        std::vector<double> X1c, Zc, Yc;
        for (int c = 0; c < kx1; ++c)
            if (c != ci) centre(X1.data() + static_cast<int64_t>(c) * n, X1c);
        for (int c = 0; c < p; ++c) xbar.push_back(centre(Y.data() + static_cast<int64_t>(c) * n, Yc));
        for (int c = 0; c < kx1; ++c)
            if (c != ci) xbar.push_back(mean(X1.data() + static_cast<int64_t>(c) * n));
        Xc = Yc;
        Xc.insert(Xc.end(), X1c.begin(), X1c.end());
        Zc = X1c;
        for (int c = 0; c < m; ++c) centre(Z2.data() + static_cast<int64_t>(c) * n, Zc);
        ybar = centre(y.data(), yc);
        std::vector<double> Ytc = yc;
        Ytc.insert(Ytc.end(), Yc.begin(), Yc.end());
        std::vector<double> R1, R0;
        if (liml::ls_resid(X1c, n, kx1 - 1, Ytc.data(), ky, R1) &&
            liml::ls_resid(Zc, n, kZ - 1, Ytc.data(), ky, R0) &&
            liml::ls_resid(Zc, n, kZ - 1, Xc.data(), kc, E) &&
            liml::ls_resid(Zc, n, kZ - 1, yc.data(), 1, u0)) {
            for (int a = 0; a < ky; ++a)
                for (int b = 0; b < ky; ++b) {
                    A[static_cast<size_t>(a) * ky + b] =
                        la::dot(R1.data() + static_cast<int64_t>(a) * n, R1.data() + static_cast<int64_t>(b) * n, n);
                    B[static_cast<size_t>(a) * ky + b] =
                        la::dot(R0.data() + static_cast<int64_t>(a) * n, R0.data() + static_cast<int64_t>(b) * n, n);
                }
            centered = true;
        }
    }
    double kappa;
    if (kappa_override >= 0) {
        kappa = kappa_override;
    } else {
        // B^{-1/2} via sym_eig(B); then eig(B^{-1/2} A B^{-1/2}); kappa = min eigenvalue
        std::vector<double> Bc = B, wB(ky);
        if (la::sym_eig(Bc.data(), ky, wB.data()) != 0) return r;
        std::vector<double> Bihalf(static_cast<size_t>(ky) * ky, 0.0);
        for (int j = 0; j < ky; ++j) {
            if (wB[j] <= 0) return r;
            double inv = 1.0 / std::sqrt(wB[j]);
            const double* vj = Bc.data() + static_cast<int64_t>(j) * ky;
            for (int c = 0; c < ky; ++c)
                for (int rr = 0; rr < ky; ++rr) Bihalf[static_cast<size_t>(c) * ky + rr] += inv * vj[rr] * vj[c];
        }
        // S = Bihalf * A * Bihalf
        std::vector<double> tmp(static_cast<size_t>(ky) * ky, 0.0), S(static_cast<size_t>(ky) * ky, 0.0);
        for (int a = 0; a < ky; ++a) for (int b = 0; b < ky; ++b) { double s = 0;
            for (int c = 0; c < ky; ++c) s += Bihalf[static_cast<size_t>(a) * ky + c] * A[static_cast<size_t>(c) * ky + b]; tmp[static_cast<size_t>(a) * ky + b] = s; }
        for (int a = 0; a < ky; ++a) for (int b = 0; b < ky; ++b) { double s = 0;
            for (int c = 0; c < ky; ++c) s += tmp[static_cast<size_t>(a) * ky + c] * Bihalf[static_cast<size_t>(c) * ky + b]; S[static_cast<size_t>(a) * ky + b] = s; }
        std::vector<double> wS(ky);
        if (la::sym_eig(S.data(), ky, wS.data()) != 0) return r;
        kappa = wS[0];  // ascending -> minimum
        if (fuller_alpha > 0) kappa -= fuller_alpha / (Ncap - static_cast<double>(kZ));
    }
    r.kappa = kappa;

    // k-class: M = X'(I-κM_Z)X = (1-κ)X'X + κ X'P_Z X ; rhs = (1-κ)X'y + κ X'P_Z y
    std::vector<double> XtX = cross(X, kx, X, kx);
    std::vector<double> Xty = cross(X, kx, Yt, 1);  // X'y is X' * (first col of Yt = y) -> kx x 1
    // X'P_Z X = (X'Z)(Z'Z)^-1(Z'X); X'P_Z y = (X'Z)(Z'Z)^-1(Z'y)
    std::vector<double> XtZ = cross(X, kx, Z, kZ);  // kx x kZ
    std::vector<double> Zty = cross(Z, kZ, Yt, 1);  // kZ x 1 (Z'y)
    // XPZX = XtZ ZtZi XtZ'
    std::vector<double> A2(static_cast<size_t>(kZ) * kx);
    for (int a = 0; a < kx; ++a) for (int w = 0; w < kZ; ++w) A2[static_cast<int64_t>(a) * kZ + w] = XtZ[static_cast<size_t>(a) * kZ + w];
    std::vector<double> XPZX = liml::quad(A2, kZ, kx, ZtZi);  // kx x kx
    // XPZy = XtZ ZtZi Zty
    std::vector<double> ZtZi_Zty(kZ, 0.0);
    for (int i = 0; i < kZ; ++i) { double s = 0; for (int j = 0; j < kZ; ++j) s += ZtZi[static_cast<size_t>(i) * kZ + j] * Zty[j]; ZtZi_Zty[i] = s; }
    std::vector<double> XPZy(kx, 0.0);
    for (int a = 0; a < kx; ++a) { double s = 0; for (int w = 0; w < kZ; ++w) s += XtZ[static_cast<size_t>(a) * kZ + w] * ZtZi_Zty[w]; XPZy[a] = s; }

    std::vector<double> M(static_cast<size_t>(kx) * kx), rhs(kx);
    for (int i = 0; i < kx * kx; ++i) M[i] = (1 - kappa) * XtX[i] + kappa * XPZX[i];
    for (int a = 0; a < kx; ++a) rhs[a] = (1 - kappa) * Xty[a] + kappa * XPZy[a];
    std::vector<double> Minv = M;
    r.beta.assign(kx, 0.0);
    if (centered) {
        // Slopes from Mc = Xc'Xc - κE'E, rhs Xc'yc - κE'u0; the constant ybar - xbar'b.
        // The full inverse by the partitioned form (the constant's row of
        // X'(I-κM_Z)X is n*xbar', as M_Z annihilates the constant):
        // [Mc^-1, -Mc^-1 xbar; ., 1/n + xbar'Mc^-1 xbar].
        std::vector<double> Mc(static_cast<size_t>(kc) * kc), rc(kc);
        for (int a = 0; a < kc; ++a) {
            const double* xa = Xc.data() + static_cast<int64_t>(a) * n;
            const double* ea = E.data() + static_cast<int64_t>(a) * n;
            for (int b = 0; b < kc; ++b)
                Mc[static_cast<size_t>(b) * kc + a] =
                    la::dot(xa, Xc.data() + static_cast<int64_t>(b) * n, n) -
                    kappa * la::dot(ea, E.data() + static_cast<int64_t>(b) * n, n);
            rc[a] = la::dot(xa, yc.data(), n) - kappa * la::dot(ea, u0.data(), n);
        }
        if (kc > 0 && la::spd_inverse(Mc.data(), kc) != 0) return r;
        std::vector<double> bs(kc), Mx(kc);
        if (kc > 0) {
            la::matvec(Mc.data(), kc, rc.data(), bs.data());
            la::matvec(Mc.data(), kc, xbar.data(), Mx.data());
        }
        // slope s of the centred system -> its column in X = [Y, X1]
        auto full = [&](int s) { return s < p ? s : (s - p < ci ? s : s + 1); };
        const int cc = p + ci;
        double bcons = ybar, vcons = 1.0 / sw;
        for (int s = 0; s < kc; ++s) {
            bcons -= xbar[static_cast<size_t>(s)] * bs[static_cast<size_t>(s)];
            vcons += xbar[static_cast<size_t>(s)] * Mx[static_cast<size_t>(s)];
        }
        std::fill(Minv.begin(), Minv.end(), 0.0);
        for (int s = 0; s < kc; ++s) {
            r.beta[static_cast<size_t>(full(s))] = bs[static_cast<size_t>(s)];
            for (int t = 0; t < kc; ++t)
                Minv[static_cast<size_t>(full(t)) * kx + full(s)] = Mc[static_cast<size_t>(t) * kc + s];
            Minv[static_cast<size_t>(cc) * kx + full(s)] = -Mx[static_cast<size_t>(s)];
            Minv[static_cast<size_t>(full(s)) * kx + cc] = -Mx[static_cast<size_t>(s)];
        }
        r.beta[static_cast<size_t>(cc)] = bcons;
        Minv[static_cast<size_t>(cc) * kx + cc] = vcons;
    } else {
        if (la::spd_inverse(Minv.data(), kx) != 0) return r;
        la::matvec(Minv.data(), kx, rhs.data(), r.beta.data());
    }
    // residuals from ACTUAL X, ESS, sigma2
    double ess = 0;
    for (int64_t i = 0; i < n; ++i) {
        double f = 0;
        for (int c = 0; c < kx; ++c) f += Xr[static_cast<int64_t>(c) * n + i] * r.beta[c];
        double e = y[i] - f;
        ess += weighted ? (*wts)[static_cast<size_t>(i)] * e * e : e * e;
    }
    r.dof_r = Ncap - static_cast<double>(kx);
    r.sigma2 = small ? ess / r.dof_r : ess / Ncap;
    r.bread = Minv;
    r.vcov.assign(static_cast<size_t>(kx) * kx, 0.0);
    for (int i = 0; i < kx * kx; ++i) r.vcov[i] = r.sigma2 * Minv[i];
    if (vce == 1 || vce == 2) {
        // V = (N/rss) * V_classical = Minv, then
        // V * ZPX' * ZPZi * Omega * ZPZi * ZPX * V with Omega = sum over
        // observations (robust) or clusters (cluster) of (Z'u)(Z'u)'
        // (no finite-sample factor), i.e.
        // the sandwich of the score rows (P_Z X)_i u_i; symmetrised. `small`:
        // robust * N/(N-k), cluster * (N-1)/(N-k) * G/(G-1).
        if (vce == 2 && (cluster_codes == nullptr || n_clusters < 1 ||
                         cluster_codes->size() != static_cast<size_t>(n)))
            return r;
        std::vector<double> C(static_cast<size_t>(kZ) * kx, 0.0);  // (Z'Z)^-1 Z'X, kZ x kx
        for (int c = 0; c < kx; ++c)
            for (int w = 0; w < kZ; ++w) {
                double s = 0;
                for (int m = 0; m < kZ; ++m) s += ZtZi[static_cast<size_t>(w) * kZ + m] * XtZ[static_cast<size_t>(c) * kZ + m];
                C[w + static_cast<size_t>(c) * kZ] = s;
            }
        const int64_t G = vce == 2 ? n_clusters : n;
        std::vector<double> S(static_cast<size_t>(G) * kx, 0.0);
        for (int64_t i = 0; i < n; ++i) {
            double f = 0;
            for (int c = 0; c < kx; ++c) f += Xr[static_cast<int64_t>(c) * n + i] * r.beta[c];
            const double e = y[i] - f;
            const int64_t g = vce == 2 ? (*cluster_codes)[static_cast<size_t>(i)] : i;
            // the scaled columns (E, Z) carry sqrt(w): divided out to get (P_Z X)_i
            const double s_i = weighted ? sq[static_cast<size_t>(i)] : 1.0;
            const double mult = !weighted ? 1.0 : (vce == 1 && fweights) ? s_i : (*wts)[static_cast<size_t>(i)];
            for (int c = 0; c < kx; ++c) {
                double xh = 0;
                if (centered) {
                    // (P_Z X)_ic = X_ic - (M_Z X)_ic; the constant projects onto itself.
                    if (c == p + ci) {
                        xh = 1.0;
                    } else {
                        const int s = c < p ? c : (c - p < ci ? c : c - 1);
                        xh = Xr[static_cast<int64_t>(c) * n + i] - E[static_cast<int64_t>(s) * n + i] / s_i;
                    }
                } else {
                    for (int w = 0; w < kZ; ++w) xh += Z[static_cast<int64_t>(w) * n + i] * C[w + static_cast<size_t>(c) * kZ];
                    xh /= s_i;
                }
                S[static_cast<size_t>(g) * kx + c] += xh * e * mult;
            }
        }
        std::vector<double> meat(static_cast<size_t>(kx) * kx, 0.0);
        for (int64_t g = 0; g < G; ++g)
            for (int a = 0; a < kx; ++a)
                for (int b = 0; b < kx; ++b)
                    meat[static_cast<size_t>(a) * kx + b] += S[static_cast<size_t>(g) * kx + a] * S[static_cast<size_t>(g) * kx + b];
        std::vector<double> T(static_cast<size_t>(kx) * kx, 0.0), V(static_cast<size_t>(kx) * kx, 0.0);
        for (int a = 0; a < kx; ++a)
            for (int b = 0; b < kx; ++b) {
                double s = 0;
                for (int c = 0; c < kx; ++c) s += Minv[static_cast<size_t>(a) * kx + c] * meat[static_cast<size_t>(c) * kx + b];
                T[static_cast<size_t>(a) * kx + b] = s;
            }
        for (int a = 0; a < kx; ++a)
            for (int b = 0; b < kx; ++b) {
                double s = 0;
                for (int c = 0; c < kx; ++c) s += T[static_cast<size_t>(a) * kx + c] * Minv[static_cast<size_t>(c) * kx + b];
                V[static_cast<size_t>(a) * kx + b] = s;
            }
        double ssa = 1.0;
        if (small) {
            const double N = Ncap, K = static_cast<double>(kx);
            ssa = vce == 2 ? (N - 1.0) / (N - K) * static_cast<double>(G) / (static_cast<double>(G) - 1.0)
                           : N / (N - K);
        }
        for (int a = 0; a < kx; ++a)
            for (int b = 0; b < kx; ++b)
                r.vcov[static_cast<size_t>(a) * kx + b] =
                    ssa * 0.5 * (V[static_cast<size_t>(a) * kx + b] + V[static_cast<size_t>(b) * kx + a]);
    }
    r.se.resize(kx);
    for (int c = 0; c < kx; ++c) r.se[c] = std::sqrt(std::max(0.0, r.vcov[static_cast<size_t>(c) * kx + c]));
    r.ok = true;
    return r;
}

}  // namespace cecon
