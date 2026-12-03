// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreghdfe's residuals() / residuals2 option: the residuals of the IV fit on the data
// with the absorbed effects partialled out, saved as a new double variable.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "piet/eval/tokenizer.h"
#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace piet::handlers {

// What ivreghdfe was asked to save: `name` is the variable (`_reghdfe_resid` for the bare
// option), `replace` true for the bare option, which drops an existing `_reghdfe_resid`
// first. Empty name: not requested.
struct IvreghdfeResidRequest {
  std::string name;
  bool replace = false;
};

// The absorbed variables' levels over a set of data rows, as the within transform reads
// them: each row's level of every absorbed variable, each level's total weight and the
// rows' weights.
struct IvreghdfeLevels {
  std::vector<std::vector<int32_t>> codes;
  std::vector<std::vector<double>> mass;
  std::vector<double> w;
};

// Builds the levels of `fe` over `rows` with row weights `w` (empty: one each). False when
// an absorbed variable cannot be read as a numeric column (`*bad` names it).
bool ivreghdfeLevels(SessionState& session, const std::vector<int64_t>& rows,
                     const std::vector<std::string>& fe, const std::vector<double>& w,
                     IvreghdfeLevels& out, std::string* bad);

// v <- M_D v, `v` over the rows `lv` was built on: v less its weighted least-squares
// projection on the levels of every absorbed variable (one: the levels' weighted means;
// several: conjugate gradients on the normal equations). False when the result is not
// orthogonal to every level (the transform did not converge).
bool ivreghdfeWithin(const IvreghdfeLevels& lv, std::vector<double>& v);

// Reads residuals(name) / bare residuals / residuals2 from the options (any abbreviation
// from `res`). Returns a refusal block when the option is malformed.
std::optional<nlohmann::ordered_json> parseIvreghdfeResidOption(
    const std::vector<std::pair<std::string, eval::OptValue>>& opts, IvreghdfeResidRequest& out);

// Whether `key` is a spelling of residuals / residuals2 (the keys parseIvreghdfeResidOption
// consumes).
bool isIvreghdfeResidKey(const std::string& key);

// Before the fit: the refusal ivreghdfe gives for this request (a named variable that
// already exists, r(110)), or the honest refusal when a term is outside what is computed
// here (factor-variable or time-series operators, a non-numeric absorbed variable).
std::optional<nlohmann::ordered_json> checkIvreghdfeResidRequest(
    SessionState& session, const IvreghdfeResidRequest& req, const std::vector<std::string>& terms,
    const std::vector<std::string>& fe);

// After the fit (the active e()): computes u = M_D (y - X b) over e(sample), where X b
// uses e(b) and M_D is the (weighted) within transform over the absorbed variables `fe`,
// writes it as the double variable req.name (missing outside e(sample), label
// "Residuals"), and posts e(resid). `weightVar` is the aweight/pweight variable or empty.
// Returns an error block on failure, nullopt on success.
std::optional<nlohmann::ordered_json> saveIvreghdfeResiduals(SessionState& session,
                                                             const IvreghdfeResidRequest& req,
                                                             const std::string& depvar,
                                                             const std::vector<std::string>& fe,
                                                             const std::string& weightVar);

// The data_mutation block announcing the saved variable (after saveIvreghdfeResiduals).
nlohmann::ordered_json ivreghdfeResidMutation(SessionState& session, const std::string& name,
                                              bool replaced);

}  // namespace piet::handlers
