// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "common.h"
#include "commands.h"

#include "core/expr_eval.h"
#include "core/ident.h"
#include "estimators/nlgmm.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>

// P7 wave — nl, gmm.
//
// Both verbs are driven by a user EXPRESSION rather than a --y/--x varlist, so
// neither uses load_glm: the columns the sample depends on are exactly the ones
// the expression names, and this file does its own listwise deletion over those.
//
//   nl   --expr "(y = {b0=2}+{b1=.5}*x1+{b2=-.2}*x2)"
//        The top-level '=' splits the dependent variable off the model; the
//        sample is the rows where the dependent variable AND every referenced
//        variable are non-missing.
//
//   gmm  --expr "(y-{b0=2}-{b1=.5}*x1-{b2=-.2}*x2)" --instruments x1,x2,z --onestep
//        The whole expression IS the residual. The sample is built the way Stata
//        builds it, in TWO stages, and the two stages are visible in the output:
//        first a markout on the instruments (4,671 rows on the P7 fixture),
//        then the rows whose residual is missing when evaluated at the initial
//        values are dropped (22 more) and reported — Stata's
//        "note: 22 missing values returned for equation 1 at initial values."
//        The count is MEASURED, never assumed; the P7 fixture happens to make
//        the two stages distinguishable because y's 22 missings and x2's 129 are
//        disjoint sets.
//
// Oracle: internal capture p7_stata.log lines 833-886.

namespace cecon {
namespace cli {

namespace {

// Drop a wrapping paren pair, so both Stata's own `(y = ...)` form and a bare
// `y = ...` are accepted. Only strips a paren that actually wraps the WHOLE
// string — "(a)+(b)" is left alone.
std::string strip_outer_parens(std::string s) {
    s = trimx(s);
    while (s.size() >= 2 && s.front() == '(' && s.back() == ')') {
        int d = 0;
        bool wraps = true;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '(') ++d;
            else if (s[i] == ')') {
                if (--d == 0 && i + 1 < s.size()) { wraps = false; break; }
            }
        }
        if (!wraps) break;
        s = trimx(s.substr(1, s.size() - 2));
    }
    return s;
}

// Index of the assignment '=' at nesting depth 0. find_assign() in common.cpp is
// paren-BLIND, which would split "{b0=2}" at the parameter's initial value; this
// one tracks () {} [] depth so only the model's own '=' is found.
size_t top_level_assign(const std::string& s) {
    int paren = 0, brace = 0, brack = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '(') ++paren;
        else if (c == ')') --paren;
        else if (c == '{') ++brace;
        else if (c == '}') --brace;
        else if (c == '[') ++brack;
        else if (c == ']') --brack;
        else if (c == '=' && paren == 0 && brace == 0 && brack == 0) {
            if (i + 1 < s.size() && s[i + 1] == '=') { ++i; continue; }   // ==
            if (i > 0 && (s[i - 1] == '=' || s[i - 1] == '<' || s[i - 1] == '>' || s[i - 1] == '!'))
                continue;                                                 // <= >= != and the tail of ==
            return i;
        }
    }
    return std::string::npos;
}

bool is_var_token(const std::string& s) {
    if (s.empty()) return false;
    if (!cecon::ident::isIdentStartByte(s[0])) return false;
    for (char c : s)
        if (!cecon::ident::isIdentByte(c)) return false;
    return true;
}

// Compile the expression body with the verb's own tag, so every rejection reads
// "nl: ..." / "gmm: ..." and surfaces as an EngineError rather than a bare
// std::runtime_error from deep inside the evaluator.
expr::Program compile_body(const std::string& body, const char* cmd) {
    expr::Options o;
    o.tag = cmd;
    o.allow_params = true;
    o.allow_vars = true;
    o.allow_coefs = false;  // _b[...] refers to a FITTED model; there is none here yet
    // {eq:var} reaches gmm, and nl's linear combinations, already expanded
    o.allow_eq_params = std::string(cmd) == "gmm" || std::string(cmd) == "nl";
    try {
        return expr::Program::compile(body, o);
    } catch (const std::runtime_error& ex) {
        throw EngineError("bad_input", ex.what());
    }
}

// Pull the expression's variables (and, for nl, the dependent variable) out of
// the dataset as a row-major n_kept x nv block, so one pointer bump per row
// feeds expr::VarSource.
struct ExprData {
    std::vector<int64_t> keep;
    std::vector<double> vals;  // ROW-major: row i's variables at vals[i*nv]
    int nv = 0;
    int64_t n = 0;
};

// `listwise_vars` decides whether the EXPRESSION's own variables take part in
// the listwise deletion. nl says yes; gmm says no, because Stata's gmm marks out
// on the instruments only and then reports the expression's remaining missings
// separately (see the file header). Either way every named column is looked up,
// so a typo is an honest missing_column error rather than a quietly smaller N.
ExprData gather_expr_vars(const Dataset& ds, const char* cmd,
                          const std::vector<std::string>& vars,
                          const std::vector<std::string>& extra_listwise, bool listwise_vars) {
    ExprData d;
    d.nv = static_cast<int>(vars.size());
    std::vector<const double*> vptr;
    vptr.reserve(vars.size());
    for (const std::string& v : vars) vptr.push_back(require_num(ds, cmd, v));
    std::vector<const double*> lw;
    if (listwise_vars) lw = vptr;
    for (const std::string& v : extra_listwise) lw.push_back(require_num(ds, cmd, v));
    d.keep = listwise_keep(lw, ds.n_rows());
    d.n = static_cast<int64_t>(d.keep.size());
    d.vals.assign(static_cast<size_t>(d.n) * static_cast<size_t>(d.nv > 0 ? d.nv : 1), 0.0);
    for (int j = 0; j < d.nv; ++j) {
        const double* src = vptr[static_cast<size_t>(j)];
        for (int64_t i = 0; i < d.n; ++i)
            d.vals[static_cast<size_t>(i) * static_cast<size_t>(d.nv) + static_cast<size_t>(j)] =
                src[d.keep[static_cast<size_t>(i)]];
    }
    return d;
}

std::vector<double> initial_values(const expr::Program& prog) {
    std::vector<double> b0;
    b0.reserve(prog.params().size());
    for (const expr::Param& p : prog.params()) b0.push_back(p.init);
    return b0;
}

// The weighted least-squares line of Y on X over the rows where Y is finite, as
// `regress Y X [w]` fits it (the missing logarithms drop out): {intercept, slope}.
std::pair<double, double> wls_line(const std::vector<double>& Y, const std::vector<double>& X,
                                   const std::vector<double>& w) {
    double sw = 0, mx = 0, my = 0;
    for (size_t i = 0; i < Y.size(); ++i) {
        if (!std::isfinite(Y[i])) continue;
        const double wi = w.empty() ? 1.0 : w[i];
        sw += wi;
        mx += wi * X[i];
        my += wi * Y[i];
    }
    if (!(sw > 0)) throw EngineError("no_obs", "no observations", "r(2000)");
    mx /= sw;
    my /= sw;
    double sxy = 0, sxx = 0;
    for (size_t i = 0; i < Y.size(); ++i) {
        if (!std::isfinite(Y[i])) continue;
        const double wi = w.empty() ? 1.0 : w[i];
        sxy += wi * (X[i] - mx) * (Y[i] - my);
        sxx += wi * (X[i] - mx) * (X[i] - mx);
    }
    const double slope = sxy / sxx;
    return {my - slope * mx, slope};
}

// A number as a Stata macro holds the result of `=exp` (16 significant digits).
std::string macro_num(double v) {
    char b[64];
    std::snprintf(b, sizeof b, "%.16g", v);
    return b;
}

// Stata's shipped substitutable-expression programs nlexp3, nlexp2, nlexp2a,
// nllog4, nllog3, nlgom4 and nlgom3: each computes its initial values from the
// sample (the asymptotes as 1.1 times the extreme value, outward, and a
// regression line of a linearizing transform on X) and returns the equation
// `Y = ...` with {name=initial} parameters and its title. {eq, title}.
std::pair<std::string, std::string> nl_builtin_sexp(const std::string& name, const std::string& y,
                                                    const std::string& x, const std::vector<double>& Yv,
                                                    const std::vector<double>& Xv,
                                                    const std::vector<double>& w) {
    if (Yv.empty()) throw EngineError("no_obs", "no observations", "r(2000)");
    constexpr double kFac = 1.1;
    const double mn = *std::min_element(Yv.begin(), Yv.end());
    const double mx = *std::max_element(Yv.begin(), Yv.end());
    const double upper = mx < 0 ? mx / kFac : mx * kFac;  // the asymptote above the data
    const double lower = mn < 0 ? mn * kFac : mn / kFac;  // and below it
    auto transformed = [&](auto fn) {
        std::vector<double> T(Yv.size());
        for (size_t i = 0; i < Yv.size(); ++i) T[i] = fn(Yv[i]);
        return T;
    };
    auto p = [](const char* nm, double v) { return std::string("{") + nm + "=" + macro_num(v) + "}"; };
    if (name == "exp2") {
        const auto [c, s] = wls_line(transformed([](double v) { return std::log(v); }), Xv, w);
        return {y + " = " + p("b1", std::exp(c)) + "*" + p("b2", std::exp(s)) + "^" + x,
                "2-parameter exp. growth curve, " + y + " = b1*b2^" + x};
    }
    if (name == "exp2a" || name == "exp3") {
        const bool rising = wls_line(Yv, Xv, w).second > 0;
        const double asym = rising ? upper : lower;
        const auto [c, s] = wls_line(transformed([&](double v) {
                                         return std::log(rising ? asym - v : v - asym);
                                     }), Xv, w);
        if (name == "exp2a")
            return {y + " = " + p("b1", asym) + "*(1 - " + p("b2", std::exp(s)) + "^" + x + ")",
                    "2-parameter asymptotic regression, " + y + " = b1*(1 - b2^" + x + ")"};
        const double b1 = rising ? -std::exp(c) : std::exp(c);
        return {y + " = " + p("b0", asym) + " + " + p("b1", b1) + "*" + p("b2", std::exp(s)) + "^" + x,
                "3-parameter asymptotic regression, " + y + " = b0 + b1*b2^" + x};
    }
    // The logistic and Gompertz curves hold the two asymptotes in macros.
    const double b = std::stod(macro_num(upper)), a = std::stod(macro_num(lower));
    if (name == "log4" || name == "log3") {
        const auto [c, s] = wls_line(transformed([&](double v) { return std::log((v - a) / (b - v)); }), Xv, w);
        const std::string tail = p("b1", b - a) + "/(1 + exp(-" + p("b2", s) + "*(" + x + " - " +
                                 p("b3", -c / s) + ")))";
        if (name == "log4")
            return {y + " = " + p("b0", a) + " + " + tail,
                    "4-parameter logistic function, " + y + " = b0 + b1/(1 + exp(-b2*(" + x + " - b3)))"};
        return {y + " = " + tail,
                "3-parameter logistic function, " + y + " = b1/(1 + exp(-b2*(" + x + " - b3)))"};
    }
    if (name == "gom4" || name == "gom3") {
        const auto [c, s] = wls_line(transformed([&](double v) { return -std::log(-std::log((v - a) / b)); }),
                                     Xv, w);
        const std::string tail = p("b1", b - a) + "*exp(-exp(-" + p("b2", s) + "*(" + x + "-" +
                                 p("b3", -c / s) + ")))";
        if (name == "gom4")
            return {y + " = " + p("b0", a) + " + " + tail,
                    "4-parameter Gompertz function, " + y + " = b0 + b1*exp(-exp(-b2*(" + x + " - b3)))"};
        return {y + " = " + tail,
                "3-parameter Gompertz function, " + y + " = b1*exp(-exp(-b2*(" + x + " - b3)))"};
    }
    throw EngineError("bad_input", "nl: --sexpprog must be exp3, exp2, exp2a, log4, log3, gom4 or gom3");
}

json iteration_log(const std::vector<NlIter>& its, const char* key) {
    json a = json::array();
    for (const NlIter& it : its) a.push_back({{key, it.obj}, {"backed_up", it.backed_up}});
    return a;
}

}  // namespace

int cmd_nl(const std::vector<std::string>& a) {
    // --sexpprog NAME --vars Y,X: one of Stata's shipped substitutable-expression
    // programs (exp3 exp2 exp2a log4 log3 gom4 gom3). This call only computes the
    // program's initial values on the estimation sample and replies with its
    // equation and title (nl_builtin_sexp); the fit is a second call with --expr.
    const std::string sexpprog = opt(a, "--sexpprog");
    const std::vector<std::string> sexpVars = split_csv(opt(a, "--vars"));
    if (!sexpprog.empty() && sexpVars.size() != 2)
        throw EngineError("bad_input", "nl: --sexpprog needs --vars Y,X");
    const std::string spec = sexpprog.empty() ? opt(a, "--expr")
                                              : "(" + sexpVars[0] + " = {b1}*" + sexpVars[1] + ")";
    std::string data = opt(a, "--data");
    std::string vce = opt(a, "--vce", "gnr");
    if (vce == "iid") vce = "gnr";
    const EsampleRequest esreq = esample_request(a, "nl");
    if (data_missing(data) || spec.empty()) {
        std::fprintf(stderr,
                     "usage: cobra nl --data f.hbin --expr \"(Y = <expr in {params} and vars>)\"\n"
                     "  [--vce gnr|robust|cluster|hc2|hc3] [--cluster V] [--weight W --wtype aw|pw|fw|iw]\n"
                     "  [--lnlsq K] [--markout V1,V2] [--iterate N] [--noconstant | --hasconstant P]\n"
                     "  [--tolerance T] [--ltolerance T] [--nrtolerance T] [--nonrtolerance]\n"
                     "  [--epsilon C] [--polish on|off]\n"
                     "  [--level P] [--keepif EXPR] [--out f.json]\n"
                     "  nonlinear least squares (Stata `nl`). Parameters are written {name=init}\n"
                     "  (or {eq:name=init}) and are solved for; every other identifier is a variable.\n"
                     "  e.g. --expr \"(y = {b0=2}+{b1=.5}*x1+{b2=-.2}*x2)\"\n"
                     "  Gauss-Newton as Stata's nl runs it (src/estimators/nlgmm.h, NlFitOptions);\n"
                     "  --polish off stops where Stata's rule stops (default on: to the minimum);\n"
                     "  aweights and pweights are normalized to the row count, a pweight takes the\n"
                     "  robust VCE; --markout drops the rows where any listed variable is missing.\n");
        return 2;
    }
    using WT = NlFitOptions::WType;
    const std::string weight_var = opt(a, "--weight"), wtype = opt(a, "--wtype");
    WT wt = WT::None;
    if (!weight_var.empty() || !wtype.empty()) {
        if (weight_var.empty()) throw EngineError("bad_input", "nl: --wtype requires --weight");
        if (wtype.empty() || wtype == "aw" || wtype == "aweight") wt = WT::Aweight;
        else if (wtype == "pw" || wtype == "pweight") wt = WT::Pweight;
        else if (wtype == "fw" || wtype == "fweight") wt = WT::Fweight;
        else if (wtype == "iw" || wtype == "iweight") wt = WT::Iweight;
        else throw EngineError("bad_input", "nl: --wtype must be aw, pw, fw or iw (got '" + wtype + "')");
    }
    if (vce != "gnr" && vce != "robust" && vce != "cluster" && vce != "hc2" && vce != "hc3")
        throw EngineError("bad_input", "nl: --vce must be gnr, robust, cluster, hc2 or hc3 (got '" + vce + "')");
    const std::string cluster_var = opt(a, "--cluster");
    if ((vce == "cluster") != !cluster_var.empty())
        throw EngineError("bad_input", "nl: --vce cluster and --cluster VAR go together");
    // Numbers the caller has already validated (PIET's nl handler evaluates
    // lnlsq() and checks the optimizer options as nl.ado does); a malformed one
    // here is a usage error.
    auto num_arg = [&a](const char* flag, double dflt) {
        if (!has(a, flag)) return dflt;
        const std::string s = opt(a, flag);
        char* end = nullptr;
        const double v = std::strtod(s.c_str(), &end);
        if (s.empty() || end == s.c_str() || *end != '\0' || !std::isfinite(v))
            throw EngineError("bad_input", std::string("nl: ") + flag + " needs a number (got '" + s + "')");
        return v;
    };
    const bool lnlsq_set = has(a, "--lnlsq");
    const double lnlsq_k = num_arg("--lnlsq", 0.0);
    const double maxiter_d = num_arg("--iterate", 300.0);
    if (maxiter_d < 0 || maxiter_d != std::floor(maxiter_d) || maxiter_d > 2147483647.0)
        throw EngineError("bad_input", "nl: --iterate needs a nonnegative integer");
    const int maxiter = static_cast<int>(maxiter_d);
    NlFitOptions fo;
    fo.tolerance = num_arg("--tolerance", 1e-6);
    fo.ltolerance = num_arg("--ltolerance", 1e-7);
    fo.nrtolerance = num_arg("--nrtolerance", 1e-5);
    fo.ignore_nrtol = has(a, "--nonrtolerance");
    fo.epsilon = num_arg("--epsilon", NlFitOptions::kStataEpsilon);
    if (!(fo.epsilon > 0)) throw EngineError("bad_input", "nl: --epsilon must be positive");
    {
        // --polish on|off: stage 2 of nl_fit_stata (nlgmm.h); the default is on.
        const std::string p = opt(a, "--polish", "on");
        if (p != "on" && p != "off") throw EngineError("bad_input", "nl: --polish must be on or off");
        fo.polish = p == "on";
    }
    const std::vector<std::string> markout = split_csv(opt(a, "--markout"));
    const bool level_set = has(a, "--level");
    const double level = std::stod(opt(a, "--level", "95"));
    if (level_set && (level < 10.0 || level > 99.99)) {
        std::fprintf(stderr, "nl: --level must be in [10, 99.99] (got %s).\n", opt(a, "--level").c_str());
        return 2;
    }

    const std::string body = strip_outer_parens(spec);
    const size_t eq = top_level_assign(body);
    if (eq == std::string::npos)
        throw EngineError("bad_input",
            "nl: --expr must have the form \"(depvar = <expression>)\" — no top-level '=' found "
            "in \"" + spec + "\"");
    const std::string dep = trimx(body.substr(0, eq));
    const std::string rhs = body.substr(eq + 1);
    if (!is_var_token(dep))
        throw EngineError("bad_input",
            "nl: the left side of '=' must be a single variable name (got \"" + dep + "\")");

    const expr::Program prog = compile_body(rhs, "nl");
    if (prog.params().empty())
        throw EngineError("bad_input",
            "nl: the model has no {parameters} to estimate — write them as {name} or {name=init}");

    const std::string original_data = data;
    const std::string keepif = opt(a, "--keepif");
    data = maybe_keepif(data, keepif);
    const Dataset& ds = acquire_data(data);
    const double* depcol = require_num(ds, "nl", dep);
    // nl.ado's markout: the dependent variable, the expression's variables, the
    // weight, the cluster variable and variables().
    // A string cluster variable marks out its empty values (nl.ado's markout
    // takes string cluster variables).
    if (!cluster_var.empty() && !ds.has(cluster_var))
        throw EngineError("missing_column", "nl: column '" + cluster_var + "' not found in dataset", cluster_var);
    const Column* strClus =
        !cluster_var.empty() && ds.col(cluster_var).dtype == DType::Factor ? &ds.col(cluster_var) : nullptr;
    std::vector<std::string> listwise_extra{dep};
    if (!weight_var.empty()) listwise_extra.push_back(weight_var);
    if (!cluster_var.empty() && !strClus) listwise_extra.push_back(cluster_var);
    for (const std::string& v : markout) listwise_extra.push_back(v);
    ExprData d = gather_expr_vars(ds, "nl", prog.variables(), listwise_extra, /*listwise_vars=*/true);
    if (strClus) {
        const int32_t* codes = strClus->codes();
        std::vector<int64_t> keep2;
        std::vector<double> vals2;
        for (int64_t i = 0; i < d.n; ++i) {
            const int32_t c = codes[d.keep[static_cast<size_t>(i)]];
            if (c < 0 || strClus->levels[static_cast<size_t>(c)].empty()) continue;
            keep2.push_back(d.keep[static_cast<size_t>(i)]);
            for (int j = 0; j < d.nv; ++j)
                vals2.push_back(d.vals[static_cast<size_t>(i) * static_cast<size_t>(d.nv) + static_cast<size_t>(j)]);
        }
        d.keep = std::move(keep2);
        if (d.nv > 0) d.vals = std::move(vals2);
        d.n = static_cast<int64_t>(d.keep.size());
    }
    // Weights: a zero weight marks the row out (an iweight's too), a negative
    // one is an error (iweights excepted), an fweight must be a whole number.
    std::vector<double> wraw;
    double sum_w = 0;
    if (!weight_var.empty()) {
        const double* wcol = require_num(ds, "nl", weight_var);
        std::vector<int64_t> keep2;
        std::vector<double> vals2;
        for (int64_t i = 0; i < d.n; ++i) {
            const double wi = wcol[d.keep[static_cast<size_t>(i)]];
            if (wi < 0 && wt != WT::Iweight)
                throw EngineError("bad_input", "negative weights encountered", "r(402)");
            if (wt == WT::Fweight && wi != std::floor(wi))
                throw EngineError("bad_input", "may not use noninteger frequency weights", "r(401)");
            if (wi == 0) continue;
            keep2.push_back(d.keep[static_cast<size_t>(i)]);
            for (int j = 0; j < d.nv; ++j)
                vals2.push_back(d.vals[static_cast<size_t>(i) * static_cast<size_t>(d.nv) +
                                       static_cast<size_t>(j)]);
            wraw.push_back(wi);
            sum_w += wi;
        }
        d.keep = std::move(keep2);
        if (d.nv > 0) d.vals = std::move(vals2);
        d.n = static_cast<int64_t>(d.keep.size());
    }
    // BUG-1269: nl words its empty and too-small samples itself (StataBE 19.5,
    // `nl (y = {b0} + {b1}*x) if x > 20` / `if x == 1`), r(2000) / r(2001).
    const int64_t n_params = static_cast<int64_t>(prog.params().size());
    if (!sexpprog.empty()) {
        const double* xcol = require_num(ds, "nl", sexpVars[1]);
        const auto [eqText, title] = nl_builtin_sexp(sexpprog, sexpVars[0], sexpVars[1],
                                                     gather_rows(depcol, d.keep), gather_rows(xcol, d.keep),
                                                     wraw);
        emit(json{{"estimator", "nl"}, {"sexpprog", {{"eq", eqText}, {"title", title}}}}, opt(a, "--out"));
        return 0;
    }
    if (d.n == 0)
        throw EngineError("no_obs", "estimation sample indicator variable eliminates all observations",
                          "r(2000)");
    std::vector<double> Y = gather_rows(depcol, d.keep);
    // The objective's weights (aweight / pweight normalized to the row count) and
    // the ANOVA sums' (the raw aweight, the normalized pweight, fw / iw as given).
    std::vector<double> wobj, w0;
    double mb_scale = 1.0;
    if (!wraw.empty()) {
        wobj = wraw;
        w0 = wraw;
        if (wt == WT::Aweight || wt == WT::Pweight) {
            const double c = static_cast<double>(d.n) / sum_w;
            for (double& v : wobj) v *= c;
            if (wt == WT::Pweight) w0 = wobj;
            mb_scale = c;
        }
    } else {
        sum_w = static_cast<double>(d.n);
    }
    // lnlsq(k): the criterion is gm*(ln(y-k) - ln(f-k)), gm the geometric mean of y-k.
    std::vector<double> Yc = Y;
    double gm = 1.0;
    if (lnlsq_set) {
        double s = 0, sw0 = 0;
        for (int64_t i = 0; i < d.n; ++i) {
            const double v = Y[static_cast<size_t>(i)] - lnlsq_k;
            if (!(v > 0)) {
                char kb[64];
                std::snprintf(kb, sizeof kb, "%.4g", lnlsq_k);
                throw EngineError("bad_input", "nonpositive value(s) among " + dep + " - " + kb +
                                                   ", cannot log transform", "r(482)");
            }
            Yc[static_cast<size_t>(i)] = std::log(v);
            const double wi = w0.empty() ? 1.0 : w0[static_cast<size_t>(i)];
            s += wi * Yc[static_cast<size_t>(i)];
            sw0 += wi;
        }
        gm = std::exp(s / sw0);
    }
    if (d.n < n_params)
        throw EngineError("no_obs", "cannot have fewer observations (" + std::to_string(d.n) +
                                        ") than parameters (" + std::to_string(n_params) + ")",
                          "r(2001)");
    if (std::all_of(Yc.begin(), Yc.end(), [&](double v) { return v == Yc[0]; }))
        throw EngineError("bad_input", dep + " has zero variance", "r(498)");

    const int nv = d.nv;
    const double* vals = d.vals.data();
    const NlResidFn resid = [&](const std::vector<double>& b, int64_t i) {
        expr::VarSource vs;
        vs.values = vals + static_cast<size_t>(i) * static_cast<size_t>(nv);
        const double f = prog.eval(b.data(), vs, nullptr);
        if (lnlsq_set) return (Yc[static_cast<size_t>(i)] - std::log(f - lnlsq_k)) * gm;
        return Yc[static_cast<size_t>(i)] - f;
    };
    // The same residual with its exact derivative (the expression's own, expr::
    // Program::eval_grad), for the polish: d r / d b = -df/db, under lnlsq(k)
    // -gm df/db / (f - k).
    const int kpar = static_cast<int>(prog.params().size());
    const NlResidGradFn resid_grad = [&](const std::vector<double>& b, int64_t i, double* gr, double* mag) {
        thread_local expr::GradWork work;
        expr::VarSource vs;
        vs.values = vals + static_cast<size_t>(i) * static_cast<size_t>(nv);
        const double f = prog.eval_grad(b.data(), vs, gr, work);
        const double yc = Yc[static_cast<size_t>(i)];
        if (lnlsq_set) {
            const double u = f - lnlsq_k, lu = std::log(u);
            for (int j = 0; j < kpar; ++j) gr[j] = -gm * gr[j] / u;
            *mag = gm * (std::fabs(yc) + std::fabs(lu));
            return (yc - lu) * gm;
        }
        for (int j = 0; j < kpar; ++j) gr[j] = -gr[j];
        *mag = std::fabs(yc) + std::fabs(f);
        return yc - f;
    };

    std::vector<std::string> pnames;
    for (const expr::Param& p : prog.params()) pnames.push_back(p.name);
    fo.w =wobj.empty() ? nullptr : wobj.data();
    fo.w0 = w0.empty() ? nullptr : w0.data();
    fo.wtype = wt;
    fo.maxiter = maxiter;
    fo.vce = vce;
    fo.mb_scale = mb_scale;
    fo.tss_scale = gm * gm;
    fo.noconstant = has(a, "--noconstant") ? 1 : 0;
    const std::string hascons = opt(a, "--hasconstant");
    for (size_t j = 0; j < pnames.size(); ++j) {
        if (!hascons.empty() && pnames[j] == hascons) fo.hasconstant = static_cast<int>(j);
        const size_t c = pnames[j].find(':');
        if (c != std::string::npos && pnames[j].substr(c + 1) == "_cons") fo.lf_cons = static_cast<int>(j);
    }
    if (!hascons.empty() && fo.hasconstant < 0)
        throw EngineError("bad_input",
                          hascons + " not found among parameters check hasconstant() option or try using nl "
                                    "without it",
                          "r(498)");
    std::vector<int64_t> clus;
    if (!cluster_var.empty()) {
        const double* ccol = strClus ? nullptr : require_num(ds, "nl", cluster_var);
        std::map<double, int64_t> id;
        clus.resize(static_cast<size_t>(d.n));
        for (int64_t i = 0; i < d.n; ++i) {
            const size_t row = static_cast<size_t>(d.keep[static_cast<size_t>(i)]);
            const double v = strClus ? static_cast<double>(strClus->codes()[row]) : ccol[row];
            auto it = id.find(v);
            if (it == id.end()) it = id.emplace(v, static_cast<int64_t>(id.size())).first;
            clus[static_cast<size_t>(i)] = it->second;
        }
        fo.cluster = clus.data();
    }
    const std::vector<double> init = initial_values(prog);
    // float() of a parameter has no exact derivative: the polish then differences (nlgmm.h)
    if (prog.differentiable()) fo.resid_grad = resid_grad;
    const NlResult r = nl_fit_stata(resid, Yc.data(), d.n, init, pnames, fo);
    if (!r.ok)
        throw EngineError("no_convergence", r.err.empty() ? "nl: the fit failed" : r.err,
                          r.err_rc > 0 ? "r(" + std::to_string(r.err_rc) + ")" : std::string());

    // Student's t on e(df_r) (the clusters less one under vce(cluster)).
    const double tc = t_critical(level == 95.0 ? 0.05 : 1.0 - level / 100.0, r.df_r);
    json coefs = json::array();
    auto stripe = [](const std::string& p) { return p.find(':') == std::string::npos ? "/" + p : p; };
    for (int j = 0; j < r.k; ++j) {
        const double b = r.beta[static_cast<size_t>(j)], se = r.se[static_cast<size_t>(j)];
        const double t = (se > 0) ? b / se : 0.0;
        coefs.push_back({{"name", stripe(r.names[static_cast<size_t>(j)])},
                         {"b", b}, {"se", se}, {"t", t},
                         {"p", (se > 0 && r.df_r > 0) ? t_twosided_pvalue(t, r.df_r) : 1.0},
                         {"ci_lo", b - tc * se}, {"ci_hi", b + tc * se}});
    }
    // nl.ado posts missing for an R-squared below 0 and for a model SS when the
    // residual SS exceeds the total.
    const json r2j = r.r2 < 0 ? json(nullptr) : json(r.r2);
    const json r2aj = (r.r2 < 0 || r.r2_adj < 0) ? json(nullptr) : json(r.r2_adj);
    const json mssj = r.rss > r.tss ? json(nullptr) : json(r.mss);
    const json mmsj = r.rss > r.tss ? json(nullptr) : json(r.mss / r.df_m);
    auto sq = [k = r.k](const std::vector<double>& m) {
        json rowsJ = json::array();
        for (int i = 0; i < k; ++i) {
            json row = json::array();
            for (int j = 0; j < k; ++j) row.push_back(m[static_cast<size_t>(j) * static_cast<size_t>(k) + static_cast<size_t>(i)]);
            rowsJ.push_back(row);
        }
        return rowsJ;
    };
    const double N = r.nobs;
    json nlj = {{"params", pnames}, {"b", r.beta}, {"init", init}, {"V", sq(r.vcov)},
                {"ic", r.ic}, {"converged", r.converged}, {"rank", r.rank}, {"N", N},
                {"sum_w", sum_w}, {"rss", r.rss}, {"tss", r.tss}, {"mss", mssj}, {"mms", mmsj},
                {"msr", r.sigma2}, {"rmse", r.rmse}, {"df_m", r.df_m}, {"df_r", r.df_r},
                {"df_t", r.df_t}, {"r2", r2j}, {"r2_a", r2aj},
                {"ll", -N / 2.0 * std::log(2.0 * 3.14159265358979323846) - N / 2.0 * std::log(r.rss / N) - N / 2.0},
                {"dev", r.res_dev}, {"cons_j", r.cons_param + 1}, {"gm_2", gm * gm},
                {"log_t", lnlsq_set ? 1 : 0},
                {"epsilon", fo.epsilon}, {"tolerance", fo.tolerance},
                {"vce", vce}};
    if (!std::isnan(r.polish_size)) {  // the polish ran: est (may be infinite: null), s, rho
        nlj["polish_size"] = std::isfinite(r.polish_size) ? json(r.polish_size) : json(nullptr);
        nlj["polish_s"] = std::isfinite(r.polish_s) ? json(r.polish_s) : json(nullptr);
        nlj["polish_rho"] = std::isfinite(r.polish_rho) ? json(r.polish_rho) : json(nullptr);
        nlj["polish_steps"] = r.polish_steps;
        nlj["polish_path_steps"] = r.polish_path_steps;
        // which path decided: the Hessian certificate ran (exact derivative; then
        // it alone resolves), the Newton steps (0: decided at the Gauss-Newton
        // answer), the answer's scaled Newton step (null: no positive definite
        // Hessian) and whether that Hessian was positive definite undamped
        nlj["newton_ran"] = r.newton_ran;
        if (r.newton_ran) {
            nlj["newton_steps"] = r.newton_steps;
            nlj["newton_s"] = std::isfinite(r.newton_s) ? json(r.newton_s) : json(nullptr);
            nlj["newton_pd"] = r.newton_pd;
        }
    }
    if (r.polish_unresolved) nlj["polish_unresolved"] = true;
    if (!r.vcov_mb.empty()) nlj["V_modelbased"] = sq(r.vcov_mb);
    if (lnlsq_set) nlj["lnlsq"] = lnlsq_k;
    if (vce == "cluster") nlj["N_clust"] = r.n_clust;

    json out = {{"estimator", "nl"}, {"depvar", dep}, {"expr", spec}, {"variables", prog.variables()},
                {"n_obs", N}, {"n_rows", d.n}, {"n_dropped_missing", ds.n_rows() - d.n},
                {"n_params", r.k}, {"vce", vce},
                {"coefs", coefs},
                {"rss", r.rss}, {"mss", mssj}, {"tss", r.tss},
                {"df_r", r.df_r}, {"df_m", r.df_m}, {"df_t", r.df_t},
                {"r2", r2j}, {"r2_adj", r2aj}, {"rmse", r.rmse}, {"res_dev", r.res_dev},
                {"has_constant", r.cons_param >= 0},
                {"iterations", iteration_log(r.iters, "rss")},
                {"converged", r.converged}, {"nl", nlj}};
    if (level_set) out["level"] = level;
    if (!weight_var.empty())
        out["weight"] = {{"var", weight_var}, {"type", wtype}, {"sum_w", sum_w}};
    std::vector<std::string> notes;
    if (r.cons_param >= 0)
        notes.push_back("Parameter " + r.names[static_cast<size_t>(r.cons_param)].substr(
                            r.names[static_cast<size_t>(r.cons_param)].find(':') == std::string::npos
                                ? 0
                                : r.names[static_cast<size_t>(r.cons_param)].find(':') + 1) +
                        " is used as a constant term during estimation.");
    if (r.polish_unresolved)
        notes.push_back("The least-squares minimum could not be resolved to full precision; the estimates are "
                        "the best point reached.");
    add_warnings(out, notes);
    if (esreq.active()) emit_esample(esreq, "nl", original_data, keepif, false, {d.keep, &ds}, out);
    emit(out, opt(a, "--out"));
    return 0;
}

int cmd_gmm(const std::vector<std::string>& a) {
    const std::vector<std::string> specs = opt_all(a, "--expr");
    std::string data = opt(a, "--data");
    const std::vector<std::string> instrs = opt_all(a, "--instruments");
    const std::string vce = opt(a, "--vce", "robust");
    const std::string wmatrix = opt(a, "--wmatrix", vce == "unadjusted" ? "unadjusted"
                                                    : vce == "cluster" ? "cluster" : "robust");
    const std::string winit = opt(a, "--winitial", "unadjusted");
    const std::string clusterVar = opt(a, "--cluster");
    const std::string wclusterVar = opt(a, "--wcluster", clusterVar);
    const std::string weightVar = opt(a, "--weight"), wtype = opt(a, "--wtype");
    const std::string eqnamesArg = opt(a, "--eqnames");
    const bool onestep = has(a, "--onestep"), igmm = has(a, "--igmm");
    (void)has(a, "--twostep");
    const EsampleRequest esreq = esample_request(a, "gmm");
    if (data_missing(data) || specs.empty() || instrs.empty()) {
        std::fprintf(stderr,
                     "usage: cobra gmm --data f.hbin --expr \"(<residual>)\" [--expr ...] "
                     "--instruments Z1,Z2 [--instruments ... one per --expr] [--eqnames a,b]\n"
                     "  [--onestep|--twostep|--igmm] [--winitial unadjusted|identity|"
                     "unadjusted_independent|identity_independent]\n"
                     "  [--wmatrix robust|unadjusted|cluster] [--wcluster V] [--vce robust|unadjusted|cluster] "
                     "[--cluster V]\n"
                     "  [--weight W --wtype aw|pw|fw|iw] [--level P] [--keepif EXPR] [--out f.json]\n"
                     "  Stata `gmm` (interactive). Each expression IS a residual; a constant is appended\n"
                     "  to every instrument list. Parameters {name} / {eq:name}; the default estimator is\n"
                     "  two-step with an unadjusted initial and a robust weight matrix.\n");
        return 2;
    }
    if (onestep && igmm) throw EngineError("bad_input", "gmm: --onestep and --igmm are exclusive");
    auto typeOf = [](const std::string& t, const char* what) {
        if (t == "robust") return 0;
        if (t == "unadjusted") return 1;
        if (t == "cluster") return 2;
        throw EngineError("bad_input", std::string("gmm: --") + what + " must be robust, unadjusted or cluster (got '" + t + "')");
    };
    const int vceT = typeOf(vce, "vce"), wmT = typeOf(wmatrix, "wmatrix");
    if ((vceT == 2 && clusterVar.empty()) || (wmT == 2 && wclusterVar.empty()))
        throw EngineError("bad_input", "gmm: cluster type needs --cluster VAR");
    int winitT = 0;
    bool winitIndep = false;
    if (winit == "unadjusted") winitT = 0;
    else if (winit == "identity") winitT = 1;
    else if (winit == "unadjusted_independent") { winitT = 0; winitIndep = true; }
    else if (winit == "identity_independent") winitT = 1;
    else throw EngineError("bad_input", "gmm: --winitial must be unadjusted, identity, unadjusted_independent or identity_independent");
    const bool level_set = has(a, "--level");
    const double level = std::stod(opt(a, "--level", "95"));
    if (level_set && (level < 10.0 || level > 99.99)) {
        std::fprintf(stderr, "gmm: --level must be in [10, 99.99] (got %s).\n", opt(a, "--level").c_str());
        return 2;
    }
    const int M = static_cast<int>(specs.size());
    if (instrs.size() != 1 && static_cast<int>(instrs.size()) != M)
        throw EngineError("bad_input", "gmm: give one --instruments, or one per --expr");

    // equations: compile, and map each program's parameters onto the global
    // first-appearance order across the equations (Stata's e(params)).
    std::vector<expr::Program> progs;
    std::vector<std::string> pnames;
    std::vector<double> b0;
    std::vector<std::vector<int>> pmap;
    std::vector<std::string> allVars;
    for (int m = 0; m < M; ++m) {
        const std::string body = strip_outer_parens(specs[static_cast<size_t>(m)]);
        if (top_level_assign(body) != std::string::npos)
            throw EngineError("bad_input",
                "gmm: --expr is the RESIDUAL, not an equation — it must not contain a top-level '=' "
                "(got \"" + specs[static_cast<size_t>(m)] + "\")");
        progs.push_back(compile_body(body, "gmm"));
        std::vector<int> mp;
        for (const expr::Param& p : progs.back().params()) {
            int at = -1;
            for (size_t q = 0; q < pnames.size(); ++q)
                if (pnames[q] == p.name) { at = static_cast<int>(q); break; }
            if (at < 0) {
                at = static_cast<int>(pnames.size());
                pnames.push_back(p.name);
                b0.push_back(p.init);
            } else if (p.init_set) {
                b0[static_cast<size_t>(at)] = p.init;
            }
            mp.push_back(at);
        }
        pmap.push_back(mp);
        for (const std::string& v : progs.back().variables())
            if (std::find(allVars.begin(), allVars.end(), v) == allVars.end()) allVars.push_back(v);
    }
    if (pnames.empty())
        throw EngineError("bad_input",
            "gmm: the model has no {parameters} to estimate — write them as {name} or {name=init}");
    std::vector<std::vector<std::string>> zs;
    std::vector<std::string> zAll;
    for (int m = 0; m < M; ++m) {
        zs.push_back(split_vars(instrs[instrs.size() == 1 ? 0 : static_cast<size_t>(m)]));
        for (const std::string& v : zs.back())
            if (std::find(zAll.begin(), zAll.end(), v) == zAll.end()) zAll.push_back(v);
    }
    std::vector<std::string> eqnames = split_csv(eqnamesArg);
    if (eqnames.size() != static_cast<size_t>(M)) {
        eqnames.clear();
        for (int m = 0; m < M; ++m) eqnames.push_back(std::to_string(m + 1));
    }

    const std::string original_data = data;
    const std::string keepif = opt(a, "--keepif");
    data = maybe_keepif(data, keepif);
    const Dataset& ds = acquire_data(data);

    // STAGE 1 — markout on the instruments, the weight and the cluster variables.
    std::vector<std::string> lw = zAll;
    if (!weightVar.empty()) lw.push_back(weightVar);
    if (vceT == 2) lw.push_back(clusterVar);
    if (wmT == 2 && wclusterVar != clusterVar) lw.push_back(wclusterVar);
    const ExprData d = gather_expr_vars(ds, "gmm", allVars, lw, /*listwise_vars=*/false);
    std::vector<int64_t> keep1;
    const double* wsrc = weightVar.empty() ? nullptr : require_num(ds, "gmm", weightVar);
    for (int64_t i = 0; i < d.n; ++i) {
        const int64_t row = d.keep[static_cast<size_t>(i)];
        if (wsrc && !(wsrc[row] > 0)) {
            if (wsrc[row] < 0) throw EngineError("bad_input", "negative weights encountered");
            continue;  // zero weight: out of the sample
        }
        keep1.push_back(i);
    }
    require_sample(static_cast<int64_t>(keep1.size()));
    const int64_t n_markout = static_cast<int64_t>(keep1.size());
    const int nv = d.nv;
    auto varIndex = [&](const std::string& v) {
        return static_cast<int>(std::find(allVars.begin(), allVars.end(), v) - allVars.begin());
    };
    // per-equation variable maps (program variable j -> column of d.vals)
    std::vector<std::vector<int>> vmap;
    for (int m = 0; m < M; ++m) {
        std::vector<int> mp;
        for (const std::string& v : progs[static_cast<size_t>(m)].variables()) mp.push_back(varIndex(v));
        vmap.push_back(mp);
    }
    auto evalEq = [&](int m, const std::vector<double>& b, const double* rowVals) {
        thread_local std::vector<double> lb, lv;
        const auto& pm = pmap[static_cast<size_t>(m)];
        lb.resize(pm.size());
        for (size_t q = 0; q < pm.size(); ++q) lb[q] = b[static_cast<size_t>(pm[q])];
        const auto& vm = vmap[static_cast<size_t>(m)];
        lv.resize(vm.size() ? vm.size() : 1);
        for (size_t q = 0; q < vm.size(); ++q) lv[q] = rowVals[vm[q]];
        expr::VarSource vs;
        vs.values = lv.data();
        return progs[static_cast<size_t>(m)].eval(lb.data(), vs, nullptr);
    };

    // STAGE 2 — drop the rows whose residual is missing at the initial values.
    std::vector<int64_t> sel;
    sel.reserve(keep1.size());
    int64_t n_init_missing = 0;
    for (int64_t i : keep1) {
        const double* rv = d.vals.data() + static_cast<size_t>(i) * static_cast<size_t>(nv);
        bool ok = true;
        for (int m = 0; m < M && ok; ++m) ok = std::isfinite(evalEq(m, b0, rv));
        if (ok) sel.push_back(i);
        else ++n_init_missing;
    }
    const int64_t n = static_cast<int64_t>(sel.size());
    if (n == 0) {
        std::fprintf(stderr, "gmm: the residual is missing on every row at the initial values.\n");
        return 1;
    }
    std::vector<double> vals(static_cast<size_t>(n) * static_cast<size_t>(nv > 0 ? nv : 1), 0.0);
    std::vector<int64_t> rows(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i) {
        rows[static_cast<size_t>(i)] = d.keep[static_cast<size_t>(sel[static_cast<size_t>(i)])];
        for (int j = 0; j < nv; ++j)
            vals[static_cast<size_t>(i) * static_cast<size_t>(nv) + static_cast<size_t>(j)] =
                d.vals[static_cast<size_t>(sel[static_cast<size_t>(i)]) * static_cast<size_t>(nv) + static_cast<size_t>(j)];
    }
    // instruments, constant last
    std::vector<std::vector<double>> Zs(static_cast<size_t>(M));
    std::vector<int> Ls;
    std::vector<const double*> Zp;
    for (int m = 0; m < M; ++m) {
        const auto& zm = zs[static_cast<size_t>(m)];
        const int L = static_cast<int>(zm.size()) + 1;
        Ls.push_back(L);
        auto& Z = Zs[static_cast<size_t>(m)];
        Z.assign(static_cast<size_t>(n) * static_cast<size_t>(L), 1.0);
        for (size_t c = 0; c < zm.size(); ++c) {
            const double* src = require_num(ds, "gmm", zm[c]);
            for (int64_t i = 0; i < n; ++i) Z[c * static_cast<size_t>(n) + static_cast<size_t>(i)] = src[rows[static_cast<size_t>(i)]];
        }
    }
    for (auto& Z : Zs) Zp.push_back(Z.data());
    // weights
    std::vector<double> wv, omv;
    double Nw = static_cast<double>(n);
    const bool freqW = wtype == "fw" || wtype == "fweight" || wtype == "iw" || wtype == "iweight";
    if (wsrc) {
        wv.resize(static_cast<size_t>(n));
        double sw = 0;
        for (int64_t i = 0; i < n; ++i) sw += (wv[static_cast<size_t>(i)] = wsrc[rows[static_cast<size_t>(i)]]);
        omv = wv;
        if (freqW) {
            Nw = sw;
        } else {
            for (double& v : wv) v *= static_cast<double>(n) / sw;
            for (size_t i = 0; i < wv.size(); ++i) omv[i] = wv[i] * wv[i];
        }
    }
    // clusters
    auto codes = [&](const std::string& var, std::vector<int64_t>* out) {
        const double* src = require_num(ds, "gmm", var);
        std::map<double, int64_t> id;
        out->resize(static_cast<size_t>(n));
        for (int64_t i = 0; i < n; ++i) {
            const double v = src[rows[static_cast<size_t>(i)]];
            auto it = id.find(v);
            if (it == id.end()) it = id.emplace(v, static_cast<int64_t>(id.size())).first;
            (*out)[static_cast<size_t>(i)] = it->second;
        }
    };
    std::vector<int64_t> vcl, wcl;
    if (vceT == 2) codes(clusterVar, &vcl);
    if (wmT == 2) codes(wclusterVar, &wcl);

    GmmExSpec sp;
    sp.M = M;
    sp.L = Ls;
    sp.Z = Zp;
    sp.n = n;
    sp.b0 = b0;
    const double* valsp = vals.data();
    sp.resid = [&](int m, const std::vector<double>& b, int64_t i) {
        return evalEq(m, b, valsp + static_cast<size_t>(i) * static_cast<size_t>(nv));
    };
    sp.w = wv.empty() ? nullptr : wv.data();
    sp.omega = omv.empty() ? nullptr : omv.data();
    sp.Nw = Nw;
    sp.winit = winitT;
    sp.winit_independent = winitIndep;
    sp.estimator = onestep ? 0 : (igmm ? 2 : 1);
    sp.wmatrix = wmT;
    sp.wclus = wcl.empty() ? nullptr : wcl.data();
    sp.vce = vceT;
    sp.vclus = vcl.empty() ? nullptr : vcl.data();
    const GmmExResult r = gmm_fit_ex(sp);
    if (!r.ok) throw EngineError(r.err_code.empty() ? "no_convergence" : r.err_code,
                                 r.err.empty() ? "gmm: the fit failed" : r.err);
    const int k = r.k, L = r.Ltot;

    // Asymptotic z inference — Stata's `gmm` header reports z, not t.
    const double zc = z_critical(level == 95.0 ? 0.05 : 1.0 - level / 100.0);
    json coefs = json::array();
    for (int j = 0; j < k; ++j) {
        const double b = r.beta[static_cast<size_t>(j)];
        const double se = std::sqrt(std::max(0.0, r.V[static_cast<size_t>(j) * static_cast<size_t>(k) + static_cast<size_t>(j)]));
        const double z = (se > 0) ? b / se : 0.0;
        const std::string& nm = pnames[static_cast<size_t>(j)];
        coefs.push_back({{"name", nm.find(':') == std::string::npos ? "/" + nm : nm},
                         {"b", b}, {"se", se}, {"z", z},
                         // erfc(|z|/sqrt2) IS the two-sided normal tail (no 1 - Phi cancellation).
                         {"p", (se > 0) ? std::erfc(std::fabs(z) * 0.7071067811865476) : 1.0},
                         {"ci_lo", b - zc * se}, {"ci_hi", b + zc * se}});
    }
    std::vector<std::string> znames = zs[0];
    znames.push_back("_cons");
    auto sq = [](const std::vector<double>& m, int dim) {
        json rowsJ = json::array();
        for (int i = 0; i < dim; ++i) {
            json row = json::array();
            for (int j = 0; j < dim; ++j) row.push_back(m[static_cast<size_t>(i) * static_cast<size_t>(dim) + static_cast<size_t>(j)]);
            rowsJ.push_back(row);
        }
        return rowsJ;
    };
    json Gj = json::array();
    for (int l = 0; l < L; ++l) {
        json row = json::array();
        for (int j = 0; j < k; ++j) row.push_back(r.G[static_cast<size_t>(j) * static_cast<size_t>(L) + static_cast<size_t>(l)]);
        Gj.push_back(row);
    }
    json eqs = json::array();
    for (int m = 0; m < M; ++m) {
        json pl = json::array();
        for (int q : pmap[static_cast<size_t>(m)]) pl.push_back(pnames[static_cast<size_t>(q)]);
        json il = zs[static_cast<size_t>(m)];
        il.push_back("_cons");
        eqs.push_back({{"name", eqnames[static_cast<size_t>(m)]}, {"params", pl}, {"instruments", il}});
    }
    const char* estName = onestep ? "onestep" : (igmm ? "igmm" : "twostep");
    json gm = {{"params", pnames}, {"b", r.beta}, {"init", b0}, {"V", sq(r.V, k)},
               {"V_modelbased", sq(r.Vmb, k)}, {"S", sq(r.S, L)}, {"W", sq(r.W, L)}, {"G", Gj},
               {"Q", r.Q}, {"Q_criterion", r.Qcrit}, {"J", r.J}, {"J_df", L - k},
               // Stata's e(N) is floor(sum of weights) for iweights (as regress); J keeps the unfloored sum
               {"N", std::floor(Nw)}, {"n_moments", L}, {"rank", k}, {"ic", r.ic}, {"equations", eqs},
               {"estimator", estName}, {"converged", r.converged}};
    if (vceT == 2 || wmT == 2) gm["N_clust"] = r.n_clust;
    json out = {{"estimator", "gmm"}, {"expr", specs[0]},
                {"n_obs", n}, {"n_dropped_missing", ds.n_rows() - n},
                {"n_instrument_markout", n_markout},  // rows surviving stage 1 (see the header)
                {"n_params", k}, {"n_moments", L},
                {"instruments", znames}, {"onestep", onestep},
                {"winitial", winit}, {"vce", vce},
                {"coefs", coefs}, {"criterion", r.Qcrit},
                {"iterations", iteration_log(r.iters, "criterion")},
                {"converged", r.converged}, {"gmm", gm}};
    if (level_set) out["level"] = level;
    std::vector<std::string> notes;
    if (n_init_missing > 0)
        notes.push_back(std::to_string(static_cast<long long>(n_init_missing)) +
                        " missing values returned for equation 1 at initial values.");
    add_warnings(out, notes);
    if (esreq.active()) emit_esample(esreq, "gmm", original_data, keepif, false, {rows, &ds}, out);
    emit(out, opt(a, "--out"));
    return 0;
}

}  // namespace cli
}  // namespace cecon
