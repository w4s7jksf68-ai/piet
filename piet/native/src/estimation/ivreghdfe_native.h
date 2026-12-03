// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreghdfe (4.1.11) on ivreg2's fit computed in PIET (ivreg2_native.h): with absorb()
// the absorbed effects are partialled out of the data before ivreg2's estimators run,
// and ivreghdfe posts its own labels and reghdfe's absorption bookkeeping over ivreg2's
// results.
#pragma once

#include <string>
#include <vector>

#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace piet::handlers {

// reghdfe's degrees-of-freedom bookkeeping of the absorbed variables `fe` (one or two),
// read from the engine's reply to the absorbed fit (`absorbed` categories, `nested_fe`,
// `k_absorbed`): one row per variable, {categories K, redundant M, K - M, inexact,
// nested}. Each has K categories and M redundant ones -- all of them when nested in a
// cluster variable, else one for every variable after the first (or for the first too
// when a nested one exists); the second of two takes the connected components it forms
// with the first. False when the reply does not carry what is needed.
bool ivreghdfeDofTable(const nlohmann::ordered_json& raw, const std::vector<std::string>& fe,
                       std::vector<std::vector<double>>& rows);

// The count of absorbed coefficients ivreghdfe partials out: the table's K - M summed,
// or 1 when that is 0 (every absorbed effect nested in a cluster variable).
double ivreghdfeAbsorbCount(const std::vector<std::vector<double>>& rows);

// Posts the bookkeeping: e(dof_table), e(df_a), e(df_a_initial), e(df_a_redundant),
// e(df_a_nested), e(N_hdfe), e(N_hdfe_extended), e(absvars), e(extended_absvars),
// e(title2), e(dofmethod).
void postIvreghdfeAbsorbed(SessionState& session, const std::vector<std::string>& fe,
                           const std::vector<std::vector<double>>& rows);
// The same with the terms as reghdfe names them: `absvars` as typed (e(absvars)),
// `extended` the table's row names (`1.a#1.b`; e(extended_absvars) without the `1.`),
// `dofmethod` the adjustments applied (e(dofmethod), not posted when empty).
void postIvreghdfeAbsorbedNamed(SessionState& session, const std::vector<std::string>& absvars,
                                const std::vector<std::string>& extended,
                                const std::vector<std::vector<double>>& rows,
                                const std::vector<std::string>& dofmethod);

// The "Absorbed degrees of freedom" table as the block carries it for the renderer:
// {rows: [{name, categories, redundant, coefs, mark}], notes: [...]}, mark `*` for a
// variable nested in a cluster variable, `?` for an inexact redundant count.
nlohmann::ordered_json ivreghdfeAbsorbedTable(const std::vector<std::string>& fe,
                                              const std::vector<std::vector<double>>& rows);

// What ivreghdfe adds once ivreg2's fit is posted (the active e()).
struct IvreghdfeFinishIn {
  bool absorb = false;                      // absorb() was typed
  std::vector<std::string> fe;              // the absorbed variables
  std::vector<std::vector<double>> dof;     // ivreghdfeDofTable's rows
  double nFull = 0, singletons = 0;         // observations before the singleton drop, dropped
  bool keepSingletons = false;
  bool singletonWarning = false;            // reghdfe's warning under keepsingletons (not nowarn)
  std::string clustvar;                     // e(clustvar) as typed (every listed variable)
  bool first = false;                       // `first`: its listing of the stored first stages
  // the terms as reghdfe names them and the adjustments applied (empty: `fe` and
  // reghdfe's default adjustments)
  std::vector<std::string> absvars, extended;
  std::vector<std::string> dofmethod = {"pairwise", "clusters", "continuous"};
};

// ivreghdfe's labels (e(cmd), e(ivreg2cmd), e(version), e(predict)), its absorbed
// bookkeeping and table, e(N_full), e(num_singletons), e(drop_singletons), and the r()
// its coefficient table leaves (r(mcmethod)). `block` is the estimation block returned.
void finishIvreghdfeNative(SessionState& session, nlohmann::ordered_json& block,
                           const IvreghdfeFinishIn& in);

}  // namespace piet::handlers
