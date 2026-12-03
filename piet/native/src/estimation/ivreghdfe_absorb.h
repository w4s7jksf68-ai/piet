// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreghdfe's absorb() (ivreghdfe 1.1.4 over reghdfe 6.13): the absorbed terms as
// reghdfe reads them (`a`, `i.a`, `a#b`, `a##b`, `name=a`, the savefe / replace
// suboptions), the reghdfe options ivreghdfe hands on with absorb() (the options its
// own syntax does not name), the degrees-of-freedom bookkeeping of the absorbed
// effects under dofadjustments(), the mobility-group variable of groupvar(), and the
// estimates of an absorbed effect saved under `name=`.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "piet/eval/tokenizer.h"
#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace piet::handlers {

// One absorbed term.
struct IvreghdfeAbsTerm {
  std::string absvar;              // as e(absvars) lists it (`i.rep78`, `a#b`), target removed
  std::string target;              // `name=...`: the variable its estimates are saved in
  std::vector<std::string> ivars;  // its grouping variables
  std::string column;              // what the fits group on: `a`, or `a#b` for several
  std::string extended;            // its e(dof_table) row: `1.a`, `1.a#1.b`
};

struct IvreghdfeAbsorb {
  std::vector<IvreghdfeAbsTerm> terms;
  bool replace = false;  // the `replace` suboption: an existing target is dropped first
};

// Reads absorb()'s contents. A refusal block when Stata refuses the term (unknown
// variable r(111), a string variable inside an interaction r(109), an invalid suboption
// r(198), an existing target r(110)) or when the form is one this version of PIET does
// not compute (slopes `c.x`, the `noisily` parse trace, saving the estimates of several
// absorbed terms).
std::optional<nlohmann::ordered_json> parseIvreghdfeAbsorb(SessionState& session, const std::string& raw,
                                                           IvreghdfeAbsorb& out);

// The fits' grouping columns, space-joined (absorb() as the engine's sample fit reads it).
std::string ivreghdfeAbsorbColumns(const IvreghdfeAbsorb& ab);

// Whether `typed` is one of the options ivreghdfe's own syntax names (ivreg2's list plus
// absorb() and residuals()), by Stata's abbreviation rule.
bool ivreghdfeOwnSyntaxOption(const std::string& typed);
// The option of ivreghdfe's own syntax `typed` spells, in full ("" when none).
std::string ivreghdfeOwnOptionName(const std::string& typed);

// reghdfe's options as ivreghdfe hands them on with absorb().
struct IvreghdfeReghdfeOpts {
  std::vector<std::string> dof = {"pairwise", "clusters", "continuous"};  // dofadjustments()
  std::string groupvar;                                                    // groupvar(name)
  bool nowarn = false;  // nowarn: no singleton warning under keepsingletons
  double verbose = 0;   // verbose(#): -1 silences that warning too
};

// Whether `typed` names an option of reghdfe's syntax that ivreghdfe's does not (and
// so reaches reghdfe). keepsingletons is read elsewhere and is not counted here.
bool isIvreghdfeReghdfeOption(const std::string& typed);

// Reads one such option: its value checks (reghdfe's messages and codes), the dof
// adjustments and the group variable. Options whose effect is reghdfe's iteration
// (tolerance, technique, ...) or its own output, which ivreghdfe stops before, are
// accepted with their checks. A refusal block otherwise.
std::optional<nlohmann::ordered_json> readIvreghdfeReghdfeOption(const std::string& typed,
                                                                 const eval::OptValue& v,
                                                                 IvreghdfeReghdfeOpts& out);

// reghdfe's degrees-of-freedom bookkeeping over the estimation sample `rows`: one row per
// absorbed term {categories K, redundant M, K - M, inexact, nested}. `clusters` are the
// cluster variables as listed (every one), `dof` the adjustments. With `group` given and
// a first pair of absorbed intercepts compared, `*group` gets each row's mobility group
// between them (numbered as reghdfe numbers them) and `*groupLabel` its label; else
// `group` is left empty. False when a variable cannot be read (`*bad` names it).
bool ivreghdfeDofBook(SessionState& session, const std::vector<int64_t>& rows, const IvreghdfeAbsorb& ab,
                      const std::vector<std::string>& clusters, const std::vector<std::string>& dof,
                      std::vector<std::vector<double>>& table, std::vector<double>* group,
                      std::string* groupLabel, std::string* bad);

// Writes groupvar(): a long variable, `group` over `rows`, missing elsewhere.
std::optional<nlohmann::ordered_json> saveIvreghdfeGroupvar(SessionState& session, const std::string& name,
                                                            const std::vector<int64_t>& rows,
                                                            const std::vector<double>& group,
                                                            const std::string& label);

// reghdfe drops the estimates an earlier fit saved (`__hdfe*` variables) whenever it runs.
void dropIvreghdfeSavedEstimates(SessionState& session);

// After the fit (the active e()): the estimates of the one absorbed term that has a
// target, saved as reghdfe saves them -- each level's (weighted) mean of y - X b over
// e(sample), a double variable labelled "[FE] <extended>", missing outside e(sample).
std::optional<nlohmann::ordered_json> saveIvreghdfeEstimates(SessionState& session, const IvreghdfeAbsorb& ab,
                                                             const std::string& depvar,
                                                             const std::string& weightVar);

}  // namespace piet::handlers
