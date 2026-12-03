// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Private interfaces shared by estimation and post-estimation command families.
// Definitions live in the functional implementation modules; default arguments
// are declared here and omitted from their out-of-line definitions.
#pragma once
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "nlohmann/json.hpp"
#include "piet/datastore.h"  // EsampleLostBy
#include "piet/session_state.h"
#include "piet/eval/errors.h"  // eval::ParsedCommand / OptValue
#include "estimation_sample_internal.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;
namespace est_detail {
struct EstimationArgvResult {
  std::vector<std::string> argv;
  double level = 95.0;
  bool errored = false;
  ojson errorBlock;
};

void captureFitFilterM4(LastModel& lm, const std::vector<std::string>& argv);
std::string cobraErrorStrM4(const CobraError& ce);
ojson cobraToEstimationM4(const ojson& raw, const std::string& cobraCmd,
                           const SessionState* session = nullptr);
bool computeYMinMaxM4(SessionState& session, const std::string& yName,
                       const std::optional<std::string>& ifExpr, double& outMin, double& outMax,
                       ojson& errBlockOut);
ojson engineErrorBlockM4(const std::string& message, const std::string& code = "engine_error");
std::string joinCommaM4(const std::vector<std::string>& v);
std::string lowerM4(std::string s);
std::string nextPathM4(const std::string& workdir, const std::string& prefix);
// A varlist whose terms carry time-series operators (`L.x`, `D.x`, `L2D.x`): each
// such term is generated under the session's tsset/xtset onto a scratch copy of the
// working frame (the expression path `generate z = L.x` takes) as a column
// `__piet_tsvK__`, and `vars` is rewritten to those columns. Returns the copy's path,
// "" when no term carries an operator, nullopt (with `err`) when it cannot be built.
std::optional<std::string> tsVarlistFrameM4(SessionState& session, std::vector<std::string>& vars,
                                            ojson& err);
double normalPvalue(double z);
std::string trimM4(const std::string& s);
std::optional<double> appendFitLevel(const eval::ParsedCommand& parsed, int sessionLevel,
                                     std::vector<std::string>& argv);
// The level(#) typed among `opts` (nullopt when it is not a number in [10, 99.99],
// Stata's r(198)), else `fallback`.
std::optional<double> typedLevelOr(const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                                   double fallback);
// The critical value of a two-sided interval at `level`: t(df) when tRef, else the
// normal's (level 95 is alpha .05 exactly; 1 - 95/100 is not .05 in binary).
double levelCritM4(double level, bool tRef, double df);
// One coefficient row's interval at `level`: b -/+ crit*se for a row with a positive
// se, crit from levelCritM4 (`bKey` names the estimate). A row whose limits are
// already that level's keeps its bytes, so a table built at the level is untouched;
// a t-referenced row without a positive df, or a row with no interval, is left as it is.
void rowLimitsAtLevelM4(ojson& row, double level, bool tRef, double df, const char* bKey = "b");
// rowLimitsAtLevelM4 over every row of a coefficient table.
void limitsAtLevelM4(ojson& rows, double level, bool tRef, double df, const char* bKey = "b");
EstimationArgvResult buildEstimationArgvM4(const std::string& cobraCmd,
                                            const eval::ParsedCommand& parsed, SessionState& session,
                                            const std::optional<std::string>& extraFe = std::nullopt);
nlohmann::json runCobraJsonM4(std::vector<std::string> args);
void applyFactorValueLabelsM4(ojson& coeftable, const SessionState& session);
struct VcovResult {
  std::vector<std::string> argv;
  bool errored = false;
  std::string errorMsg;
  // Stata's own rc for a refusal that is not the generic r(198) (ppmlhdfe's
  // r(3498)/r(9)); 0 = the unsupported_option r(198). vcovErrorBlockM4 builds it.
  int rc = 0;
};
ojson vcovErrorBlockM4(const VcovResult& vr);
// Whose option parser reads vce() and cluster(): Stata's _vce_parse (logit,
// probit, xtreg, poisson, nbreg), ivregress's own, or ppmlhdfe's.
enum class ClusterOptParserM4 { kVceParse, kIvregress, kPpmlhdfe };
// What that parser refuses about the cluster variables -- one that is not in the
// data, a second one where the fit takes one, vce() paired with cluster() --
// before any engine call, with Stata's rc and wording (definition:
// estimation_support.cpp).
std::optional<ojson> clusterSpecRefusalM4(const eval::ParsedCommand& parsed, SessionState& session,
                                          ClusterOptParserM4 parser, bool multiwayVceRefused,
                                          bool legacyOneVar = true);
inline constexpr double kZ975 = 1.959963984540054;  // qnorm(0.975)
VcovResult vcovFromOpts(const eval::ParsedCommand& parsed, bool* sawRobustFlag = nullptr);
void pushLevelIfGivenM4(const eval::ParsedCommand& parsed, std::vector<std::string>& argv);
ojson runP7Mle(const std::string& cobraCmd, std::vector<std::string> cobraArgs,
               SessionState& session, ojson* rawOut = nullptr, bool recordSample = false);
// BUG-1196 (likelihood_support.cpp, beside runP7Mle): e(b)/e(V) posted for the fits
// whose Stata stripe the coefficient table does not carry.
struct AncillaryEbColM4 {
  std::string stata;   // Stata's column name
  std::string engine;  // the engine's `e_V` name; "" = a structural 0 column
  double b = 0;
};
bool depvarEqColsM4(const std::string& depvar, const ojson& coefs, const char* bKey,
                    std::vector<AncillaryEbColM4>& out);
bool postAncillaryEbM4(SessionState& session, const ojson& raw,
                       const std::vector<AncillaryEbColM4>& cols);
// Upper tail of chi2(df) at x (estimation_glm.cpp): a model test's p-value.
double chi2UpperTailM4(double df, double x);
// fracreg's e() contract beyond e(b)/e(V), from the fit's reply (categorical_estimation.cpp).
void postFracregContractM4(SessionState& session, const ojson& raw);
std::vector<std::string> splitTokensM4(const std::string& s);
std::vector<std::string> parseAtNumlistM4(const std::string& at);
void fillCoeftableStatsM4(ojson& block);
std::optional<std::string> applyIfFilterM4(SessionState& session, const std::string& hbinPath,
                                           const std::optional<std::string>& ifExpr,
                                           ojson& errBlockOut,
                                           const std::optional<std::string>& inRange = std::nullopt);
// The working-frame rows of `lm`'s estimation sample: those whose hidden e(sample) cell
// (kEsampleColumn) holds the fit's install serial. nullopt when the mask is not on the
// working frame (LastModel::esample not kColumn, no data, no mask column).
std::optional<std::vector<int64_t>> esampleRowsM4(SessionState& session, const LastModel& lm);
// The working frame's f64 column `name`, nullptr when there is none.
const double* f64ColumnM4(SessionState& session, const std::string& name);
// The absorbed variables' degrees-of-freedom bookkeeping of reghdfe, which ppmlhdfe
// runs too (BUG-1510; the rules are stated at the reghdfe call in
// linear_estimation.cpp): per absorbed variable, in absorb() order, its categories K,
// the redundant ones M, and the Inexact? and Nested? flags of e(dof_table). `rr` is the
// fit's reply (absorbed, nested_fe, k_absorbed, n_rows or n_obs); with three or more
// variables the pairwise components are counted over `lm`'s e(sample) rows. nullopt
// when an absorbed term is not a plain numeric variable or the rows are not available.
struct HdfeDofM4 {
  std::vector<std::string> names;  // e(extended_absvars), the dof_table rows
  std::vector<double> K, M, inexact, nested;
};
std::optional<HdfeDofM4> hdfeAbsorbedDofM4(SessionState& session, const LastModel& lm,
                                           const ojson& rr);
}  // namespace est_detail
// Cross-TU (defined in did_estimation.cpp, consumed by did_two_period.cpp and
// postestimation/estimation_diagnostics.cpp):
ojson csdidToEstimationM4(const ojson& raw, const std::string& subcmd);
// csdid-ematrix-post: one {names, b, V} posting of the csdid engine reply
// (`attgt`, `agg_simple|event|group|calendar`, or estat_event's {e_b, e_V}),
// the coefficient table Stata prints for it (one row per posted column, the
// full `eq:name` as the row name, normal-based z/p/CI from sqrt(V_ii)), and
// the e(b)/e(V) install. Defined in did_estimation.cpp.
struct CsdidPostingM4 {
  std::vector<std::string> names;
  std::vector<double> b;
  std::vector<double> V;  // row-major K x K; NaN = missing
};
std::optional<CsdidPostingM4> csdidPostingM4(const ojson& raw, const std::string& key);
ojson csdidPostedCoeftableM4(const CsdidPostingM4& P);
void postCsdidPostingM4(SessionState& session, const CsdidPostingM4& P,
                        const std::string& bName = "b", const std::string& vName = "V");
// `expand N [if] [in]` (datamgmt/data_observation_expansion.cpp; runExpand, declared in
// piet/handlers/observations.h, is its unqualified form).
ojson runExpandIf(const std::string& countArg, const std::optional<std::string>& genVar,
                  const std::optional<std::string>& ifExpr,
                  const std::optional<std::string>& inRange, SessionState& session);
// FU-475 (linear_estimation.cpp, beside runRegress): the named r(198) for a fit whose
// regressors carry a time-series operator and whose restriction the engine's
// --keepif cannot apply after those operators (`in`, `_n`/`_N`, an operator in
// the `if` itself); nullopt otherwise.
std::optional<ojson> tsFitRestrictionRefusal(const eval::ParsedCommand& parsed,
                                             const std::string& stataCmd);
// e(df_a) after areg / reghdfe from the engine's FE reply (linear_estimation.cpp, beside
// runRegress, where the counting rules are cited); ivreghdfe's iv reply reads it as
// "reghdfe" (runIvRegress). nullopt = not derivable, nothing posted.
std::optional<double> absorbedDofA(const ojson& raw, const std::string& stataCmd);
// FU-475's refit half (postestimation/postestimation_context.cpp): the named refusal for a
// post-estimation re-fit of a TS-operator fit whose `if` the engine applied
// (lm.fitKeepif); nullopt otherwise.
std::optional<ojson> postestTsKeepifRefusalM4(const std::string& verb, const LastModel& lm);
// Cross-TU (defined in postestimation/postestimation_context.cpp, consumed by
// runBoottest in postestimation/bootstrap_inference.cpp):
bool boottestRefitMatchesFitM4(const LastModel& lm, ojson& reject);
bool boottestFitLacksConstantM4(const LastModel& lm);
}  // namespace piet::handlers
