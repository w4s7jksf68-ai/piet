// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreg2 / xtivreg2 computed in PIET: the estimators, variances and statistics of
// the community command ivreg2 (4.1.12) and its panel wrapper xtivreg2 (1.0.17),
// recomputed from the data over the fit's e(sample) and posted as ivreg2 posts them.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace piet::handlers {

// Every ivreg2 option this module reads, parsed by runIvreg2 (areg_ivreg2_aliases.cpp).
struct Ivreg2NativeIn {
  std::string cmd = "ivreg2";  // ivreg2 | xtivreg2
  std::string cmdline;
  // the model as typed: dependent variable, endogenous regressors, included
  // exogenous regressors and excluded instruments (factor-variable and time-series
  // tokens intact)
  std::string depvar;
  std::vector<std::string> endog, exog, exexog;
  // estimator: iv (2SLS, OLS without endogenous regressors), gmm2s, liml, kclass, cue
  std::string est = "iv";
  double fuller = 0, kclass = 0;
  bool coviv = false;
  // variance
  bool robust = false;
  std::vector<std::string> cluster;  // zero, one or two variables
  std::string kernel;                // empty: no kernel (AC/HAC off)
  double bw = 0;
  bool bwAuto = false;               // bw(auto): Newey-West (1994) automatic bandwidth
  std::string kernelTyped;  // kernel() as typed (resolved by runIvreg2)
  double dkraay = 0;
  bool kiefer = false;
  bool center = false;
  bool small = false, noconstant = false, noid = false, nocollin = false;
  std::vector<std::string> partial;  // partial() variables, `_cons` excluded
  bool partialCons = false;          // partial(_cons) alone
  double dofminus = 0, sdofminus = 0;
  std::vector<std::string> orthog, endogtest, redundant;
  bool first = false, ffirst = false, savefirst = false;
  bool rf = false, saverf = false, sfirst = false, savesfirst = false;
  std::string savefprefix, saverfprefix, savesfprefix;
  std::string xtmodel;  // xtivreg2: fe | fd
  std::string wtype;    // aweight | pweight | fweight | iweight (empty: none)
  std::string wexp;     // the weight variable the fit reads (a name; an expression's temporary)
  std::string wexpText; // the weight expression as typed (e(wexp))
  // ivreghdfe with absorb(): the absorbed variables' effects are partialled out of every
  // column of the fit (weighted by the fit's weights) before it runs, as ivreghdfe hands
  // its data to ivreg2 (the collinearity sweep reads the data as typed). `absorbCt`, the
  // count of absorbed coefficients (or 1 when every absorbed effect is nested in a
  // cluster variable), joins sdofminus and e(partial_ct) and is posted as e(partialcons).
  // Empty for ivreg2 and xtivreg2.
  std::vector<std::string> absorb;
  double absorbCt = 0;
  // ivreghdfe's nopartialsmall (without absorb()): the partialled-out count stays out of
  // the small-sample adjustment sdofminus and e(partialsmall) is not posted. False for
  // ivreg2 and xtivreg2 (their parsers do not take it).
  bool nopartialsmall = false;
  // ivreghdfe's bvclean: the stored stages' e(b)/e(V) are posted on the columns the fit
  // used, without the base and omitted columns put back. False for ivreg2 and xtivreg2.
  bool bvclean = false;
};

// Recompute the fit runIvRegress just installed (the active e()) as ivreg2 does and
// post ivreg2's e(): e(b) and e(V) of the requested estimator and variance, the
// fit statistics, identification and overidentification tests, the first-stage
// block's statistics, the macros and matrices, and the stored reduced-form and
// first-stage estimates the options ask for. `block` is the estimation block the
// caller will return; its coefficient table is redrawn from the posted e(b)/e(V).
// Returns an error block when ivreg2 refuses the fit (its message and code), and
// nullopt on success or when the design is outside what is computed here (then
// `*posted` is false and the caller's posting stands).
std::optional<nlohmann::ordered_json> postIvreg2Native(SessionState& session,
                                                       const Ivreg2NativeIn& in,
                                                       nlohmann::ordered_json& block,
                                                       bool* posted);

// The design machinery of this fit, shared with the official panel IV command
// (xtivreg_official.cpp), which builds its variable lists the same way. `rows` are
// data rows; time-series operators read the session's tsset panel and time.
//  * ivDesignExpand: fvexpand a token list over `rows` (factor levels with their
//    base marked `b`, `op(a/b).x` and `op.(x y)` spelled out). Returns 0 when
//    expanded, 1 for a form not expanded here (`*msg` says which), 2 for Stata's
//    refusal (`*msg`, `*rc`).
//  * ivDesignColumn: one term's values over `rows` (NaN where missing); false when
//    the term cannot be read.
//  * ivDesignCollinear: the positions of `names` that are linear combinations of
//    the earlier ones (with a constant when `cons`), unweighted, as _rmcoll finds them.
//  * ivDesignOmitted / ivDesignMarkOmitted: a base or omitted term; a term's name
//    once found collinear (`o.x`).
int ivDesignExpand(SessionState& session, const std::vector<int64_t>& rows,
                   const std::vector<std::string>& toks, std::vector<std::string>& out, std::string* msg,
                   int* rc);
bool ivDesignColumn(SessionState& session, const std::vector<int64_t>& rows, const std::string& term,
                    std::vector<double>& out);
std::vector<size_t> ivDesignCollinear(SessionState& session, const std::vector<int64_t>& rows,
                                      const std::vector<std::string>& names, bool cons, bool* bad);
bool ivDesignOmitted(const std::string& term);
std::string ivDesignMarkOmitted(const std::string& term);
bool ivDesignHasString(SessionState& session, const std::string& term);

// The Stock-Yogo (2005) weak-identification critical values ivreg2 lists under its
// Cragg-Donald F (ivreg2_stock_yogo.cpp): for e(model) iv/gmm2s the 2SLS relative-bias
// and size rows, for liml (without fuller) and cue the LIML size rows, for liml with
// fuller the Fuller relative and maximum bias rows; k2 = e(exexog_ct), nendog =
// e(endog_ct). Each (label, value) where the tables have a value; none: not available.
std::vector<std::pair<std::string, double>> ivreg2StockYogo(const std::string& model, bool fuller, int k2,
                                                            int nendog);

}  // namespace piet::handlers
