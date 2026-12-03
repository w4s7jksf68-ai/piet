// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Instrumental variables.
#include "piet/handlers/estimates_tables.h"
#include "piet/handlers/estimation.h"
#include "piet/handlers/observations.h"  // runDrop (xtivreg2 savefirst)
#include "estimation_families_internal.h"  // fit_detail::fewClustersRankM4
#include "core/distributions.h"  // t_critical / z_critical (shared with cobra)
#include "piet/handlers/vce_types.h"
#include "matrix/lapack_dsyevr.h"  // ivreg2 condition numbers and canonical correlations
#include "estimator_command_support.h"  // e3::invsym
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_set>
#include "piet/cclass.h"  // kSetMarkerPrefix: `set iterlog` (ivregress absorb()'s e(map_log))
#include "piet/cobra_runner.h"
#include "piet/cobra_session.h"
#include "piet/display_hardening.h"
#include "piet/eval/errors.h"
#include "piet/eval/exprfns.h"
#include "piet/eval/macros.h"
#include "piet/inrange_filter.h"
#include "piet/loops.h"  // expandVarlist (the identification count)
#include "piet/mutation_result.h"
#include "piet/settings.h"
#include "piet/strutil.h"
#include "io/win_compat.h"  // cecon::native_unlink (BUG-050 wide unlink)
#include "piet/translate.h"
#include "piet/scratch_seq.h"
#include "piet/stata_format.h"
#include "estimation_internal.h"
#include "estimators/posthest.h"  // cecon::margins_parse_at (header-inline)

#include "extended_estimation_internal.h"
#include "estimation_options.h"
#include "ivreghdfe_residuals.h"  // ivreghdfe residuals() / residuals2
#include "ivreghdfe_native.h"     // ivreghdfe's absorbed bookkeeping
#include "ivreghdfe_absorb.h"     // ivreghdfeOwnSyntaxOption
#include "ivml_results.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;
using namespace est_detail;
namespace extended_fit_detail {}
using namespace extended_fit_detail;
using namespace extended_estimation_vocab;

namespace extended_fit_detail {

// ── `first` / ivreg2 `partial()` helpers (task w2b-iv-options) ──────────────

// Stata's coefficient-table name column: 12 wide, right-aligned, long names
// abbreviated with `~` the way the regress family does.
std::string coefStubM4b(const std::string& name) {
  std::string n = (name == "(intercept)") ? std::string("_cons") : name;
  // Widths count CHARACTERS (StataBE, scratch-r150/uni-v/p4.do): a name past 12
  // keeps its first 10 characters, `~` and its last character, never splitting a
  // UTF-8 sequence.
  const size_t cps = cecon::ident::codePointCount(n);
  if (cps > 12) {
    size_t last = n.size();
    do {
      --last;
    } while (last > 0 && (static_cast<unsigned char>(n[last]) & 0xC0) == 0x80);
    n = cecon::ident::truncateCodePoints(n, 10) + "~" + n.substr(last);
    return n;  // exactly 12 characters
  }
  return std::string(12 - cps, ' ') + n;
}

std::string padLeftM4b(const std::string& s, size_t w) {
  const size_t n = cecon::ident::codePointCount(s);
  return n >= w ? s : std::string(w - n, ' ') + s;
}

double numberAtM4b(const ojson& obj, const char* key, const std::string& name) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_object()) return std::nan("");
  const ojson& m = obj[key];
  if (!m.contains(name) || !m[name].is_number()) return std::nan("");
  return m[name].get<double>();
}

// One first stage's coefficient table, 78 columns, from the engine's own
// `--savefirst` estimate (apps/cmds/common.cpp add_first_stage: b, se, t, p and
// the CI off df_r): the cluster note, the rules and one row per name in `names`
// order. Shared by firstStageTextM4b and ivregress's report (ivregressFirstHeaderM4b).
std::string firstStageTableM4b(const ojson& fs, const std::vector<std::string>& names,
                               const std::string& vcov, const std::string& clustvar) {
  const std::string depvar = fs.value("depvar", std::string());
  std::string out;
  char buf[160];
  const bool robust = vcov != "iid" && !vcov.empty();
  if (vcov == "cluster" && fs.contains("n_clusters") && fs["n_clusters"].is_number()) {
    const std::string adj = "(Std. err. adjusted for " +
                            std::to_string(static_cast<long long>(fs["n_clusters"].get<double>())) +
                            " clusters in " + clustvar + ")";
    out += padLeftM4b(adj, 78) + "\n";
  }
  out += std::string(78, '-') + "\n";
  if (robust) out += "             |               Robust\n";
  out += coefStubM4b(depvar) + " | Coefficient  " + (robust ? "std. err." : "Std. err.") +
         "      t    P>|t|     [95% conf. interval]\n";
  out += std::string(13, '-') + "+" + std::string(64, '-') + "\n";
  // The cells are the coefficient table's %9.0g (w2b_estim.log:896 `_cons |
  // 2.505772   1.106975 ... .2890918    4.722452`), not display's default, which
  // gives 2.5057717 (BUG-1548).
  auto cell = [](double v) { return fmt::general(v, 9, 0); };
  for (const auto& name : names) {
    const double b = numberAtM4b(fs, "coef", name);
    const double se = numberAtM4b(fs, "se", name);
    const double t = numberAtM4b(fs, "tstat", name);
    const double p = numberAtM4b(fs, "pvalue", name);
    const double lo = numberAtM4b(fs, "ci_lo", name);
    const double hi = numberAtM4b(fs, "ci_hi", name);
    std::string row = coefStubM4b(name) + " |";
    if (!std::isfinite(b) || !std::isfinite(se)) {
      row += padLeftM4b("(omitted)", 11);
    } else {
      row += padLeftM4b(cell(b), 11) + padLeftM4b(cell(se), 11);
      std::snprintf(buf, sizeof(buf), "%9.2f%8.3f", t, p);
      row += buf;
      row += padLeftM4b(cell(lo), 13) + padLeftM4b(cell(hi), 12);
    }
    out += row + "\n";
  }
  out += std::string(78, '-');
  return out;
}

// One first stage as ivreghdfe/ivreg2's `first` prints it here: a title, the
// stage's Number of obs and Root MSE, then its table (firstStageTableM4b). Only
// what the engine's estimate carries is printed. `names` is the row order.
std::string firstStageTextM4b(const ojson& fs, const std::vector<std::string>& names,
                              const std::string& vcov, const std::string& clustvar) {
  const std::string depvar = fs.value("depvar", std::string());
  std::string out = "first-stage regression of " + depvar + " (option first)\n";
  char buf[160];
  if (fs.contains("n_obs") && fs["n_obs"].is_number()) {
    std::snprintf(buf, sizeof(buf), "%56s%-14s= %6lld\n", "", "Number of obs",
                  static_cast<long long>(fs["n_obs"].get<double>()));
    out += buf;
  }
  if (fs.contains("rmse") && fs["rmse"].is_number()) {
    std::snprintf(buf, sizeof(buf), "%56s%-14s= %6.4f\n", "", "Root MSE", fs["rmse"].get<double>());
    out += buf;
  }
  out += "\n";
  return out + firstStageTableM4b(fs, names, vcov, clustvar);
}

// The header ivregress prints above each first-stage table (ivregress's `first` report):
// Number of obs, F(df_m,
// df_r), Prob > F, R-squared, Adj R-squared, Root MSE (StataBE 19.5, BUG-1227;
// w2b_estim.log:883-890 `ivregress 2sls y x2 (x1 = z1), first`: F(2, 57) 4.11, Prob >
// F 0.0215, R-squared 0.1261, Adj R-squared 0.0954, Root MSE 3.0236). From the
// engine's stage: n_obs, df_r (N - K), rss, rmse and e_V; `tss` is the stage depvar's
// sum of squares over e(sample), centred when the stage has a constant and raw under
// noconstant, as regress takes it (NaN when not known: the two R-squared lines then
// read `.`; `ivregress ..., first noconstant` R-squared .7476, Adj R-squared .7389 =
// 1 - (1 - R2) N / df_r). F is the Wald test of every slope with the stage's own VCE
// (ivregress's first-stage `test`), which under the default VCE is regress's
// model F; Prob > F is Ftail(q, df_r, F), df_r staying N - K under cluster().
std::string ivregressFirstHeaderM4b(const ojson& fs, double tss, bool hasCons) {
  auto num = [&fs](const char* k) {
    return fs.contains(k) && fs[k].is_number() ? fs[k].get<double>() : std::nan("");
  };
  const double n = num("n_obs"), dfR = num("df_r"), rss = num("rss"), rmse = num("rmse");
  // Wald F over the slopes: b_s' V_ss^{-1} b_s / q, a slope with no positive
  // variance (omitted) left out of the test as `test` drops it.
  double F = std::nan(""), q = 0;
  if (fs.contains("e_V") && fs["e_V"].is_object() && fs["e_V"].contains("names") &&
      fs["e_V"].contains("matrix")) {
    const ojson& vn = fs["e_V"]["names"];
    const ojson& vm = fs["e_V"]["matrix"];
    std::vector<size_t> idx;
    for (size_t i = 0; i < vn.size(); ++i) {
      const std::string nm = vn[i].is_string() ? vn[i].get<std::string>() : std::string();
      if (nm.empty() || nm == "(intercept)" || nm == "_cons") continue;
      if (i < vm.size() && vm[i].is_array() && i < vm[i].size() && vm[i][i].is_number() &&
          vm[i][i].get<double>() > 0 && std::isfinite(numberAtM4b(fs, "coef", nm)))
        idx.push_back(i);
    }
    const size_t k = idx.size();
    std::vector<std::vector<double>> a(k, std::vector<double>(k + 1, 0.0));
    bool ok = k > 0;
    for (size_t r = 0; ok && r < k; ++r) {
      for (size_t c = 0; c < k; ++c) {
        const ojson& cell = vm[idx[r]][idx[c]];
        if (!cell.is_number()) ok = false;
        else a[r][c] = cell.get<double>();
      }
      a[r][k] = numberAtM4b(fs, "coef", vn[idx[r]].get<std::string>());
    }
    // Gaussian elimination with partial pivoting: x = V_ss^{-1} b_s.
    for (size_t c = 0; ok && c < k; ++c) {
      size_t piv = c;
      for (size_t r = c + 1; r < k; ++r)
        if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) piv = r;
      if (!(std::fabs(a[piv][c]) > 0)) {
        ok = false;
        break;
      }
      std::swap(a[c], a[piv]);
      for (size_t r = 0; r < k; ++r) {
        if (r == c) continue;
        const double f = a[r][c] / a[c][c];
        for (size_t j = c; j <= k; ++j) a[r][j] -= f * a[c][j];
      }
    }
    if (ok) {
      double w = 0;
      for (size_t r = 0; r < k; ++r)
        w += numberAtM4b(fs, "coef", vn[idx[r]].get<std::string>()) * (a[r][k] / a[r][r]);
      q = static_cast<double>(k);
      F = w / q;
    }
  }
  double p = std::nan("");
  if (std::isfinite(F) && q > 0 && std::isfinite(dfR) && dfR > 0) {
    char expr[160];
    std::snprintf(expr, sizeof(expr), "Ftail(%.17g,%.17g,%.17g)", q, dfR, F);
    if (const auto v = eval::evalArith(expr, nullptr)) {
      try {
        p = std::stod(*v);
      } catch (...) {
      }
    }
  }
  const double r2 = (std::isfinite(tss) && tss > 0 && std::isfinite(rss)) ? 1.0 - rss / tss
                                                                         : std::nan("");
  const double r2a = std::isfinite(r2) && dfR > 0
                         ? 1.0 - (1.0 - r2) * (hasCons ? n - 1.0 : n) / dfR
                         : std::nan("");
  char buf[160];
  auto line = [&buf](const std::string& label, const char* fmt, double v) {
    char val[64];
    if (std::isfinite(v)) std::snprintf(val, sizeof(val), fmt, v);
    else std::snprintf(val, sizeof(val), "%6s", ".");
    std::snprintf(buf, sizeof(buf), "%56s%-14s= %s\n", "", label.c_str(), val);
    return std::string(buf);
  };
  std::string out;
  if (std::isfinite(n)) {
    // _coef_table_header's %#.0fc: thousands separated by commas.
    std::string digits = std::to_string(static_cast<long long>(n));
    for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3) digits.insert(i, ",");
    std::snprintf(buf, sizeof(buf), "%56s%-14s= %6s\n", "", "Number of obs", digits.c_str());
    out += buf;
  }
  char fl[64];
  std::snprintf(fl, sizeof(fl), "F(%.0f, %.0f)", q, dfR);
  out += line(fl, "%6.2f", F);
  out += line("Prob > F", "%6.4f", p);
  out += line("R-squared", "%6.4f", r2);
  out += line("Adj R-squared", "%6.4f", r2a);
  out += line("Root MSE", "%6.4f", rmse);
  return out;
}

// ivreg2's `ffirst` output: the summary block of the first-stage statistics, one row
// per endogenous regressor, from the engine's e(first) column (`ffirst`, rows in
// cecon::ivreg2_first_stat_rows() order: F df df_r pvalue at 3-6, SW chi2/p at 11-12,
// SW F at 7). The full first-stage tables are `first`'s, not printed here.
std::string ffirstSummaryTextM4b(const ojson& stages, const std::vector<std::string>& endog) {
  std::string out = "Summary results for first-stage regressions\n"
                    "-------------------------------------------\n\n";
  char buf[200];
  for (const auto& e : endog) {
    if (!stages.contains(e) || !stages[e].contains("ffirst") || !stages[e]["ffirst"].is_array() ||
        stages[e]["ffirst"].size() != 21)
      continue;
    const ojson& f = stages[e]["ffirst"];
    auto at = [&](size_t i) { return f[i].is_number() ? f[i].get<double>() : std::nan(""); };
    // The name column is 12 CHARACTERS wide, left-aligned (not bytes).
    std::string eStub = cecon::ident::truncateCodePoints(e, 12);
    eStub += std::string(12 - cecon::ident::codePointCount(eStub), ' ');
    std::snprintf(buf, sizeof(buf),
                  "%s | F(%3.0f,%6.0f) = %9.2f  P-val = %6.4f | SW Chi-sq(%3.0f) = %9.2f  P-val = "
                  "%6.4f | SW F(%3.0f,%6.0f) = %9.2f\n",
                  eStub.c_str(), at(4), at(5), at(3), at(6), at(8), at(11), at(12), at(8),
                  at(9), at(7));
    out += buf;
  }
  return out;
}

// ivreg2 `savefirst`: one first stage stored as `estimates store NAME, title("First-
// stage regression: ENDOG")` (ivreg2), from the engine's stage (b, se,
// e_V, N, rmse, df_r, df_m, k_eq, n_clusters; apps/cmds/common.cpp add_first_stage).
// The stage is made the active e() for the store and then superseded by the parent
// fit, as in ivreg2, which stores the stages before it posts its own results: the
// parent's `lm` is copied for the data and sample, with a fresh fit serial. The stage is
// a posting of b and V (xtivreg2's on its within-transformed data, ivreg2's under its
// own small-sample and weighting rules), so the model is marked as one the engine cannot
// refit (ivreg2_stage, as ivreg2_native.cpp's stored stages are): test / lincom / nlcom /
// testparm read e(b), e(V) and e(df_r) as Stata's do, and predict / margins refuse by
// name instead of refitting another regression on the data in memory. Every e() name it posts
// beyond setLastModel's own is noted on the fit, so the parent's setLastModel drops
// them again. e() as the oracle's probe lists it: cmd ivreg2, model first, depvar,
// N, rmse, df_r, df_m, k_eq, N_clust, vce `robust cluster`, vcetype Robust, clustvar.
// xtivreg2 (`xt` non-null) re-stores each stage with e(cmd) xtivreg2, the panel
// scalars and an EMPTY title (xtivreg2: the stage is restored, re-posted
// and stored with title(`e(_estimates_title)'), which a restore does not set;
// w2d_uncovered_xtivreg2.log:2714 `st1x1 | xtivreg2  x1  3` with no title).
// When ivreg2_native.cpp computes the fit (postIvreg2Native), it stores every first
// stage again, under the same name, from the fit's first-stage system as ivreg2 does
// (with e(S), the base columns and ivreg2's dof()); this engine stage then stands only
// where that fit is not computed.
// Returns the error block of a failed store, or nullopt.
struct XtivPanelM4b {
  double N_g = 0, g_min = 0, g_avg = 0, g_max = 0;
  bool clustered = false;
  std::string ivar, tvar;
};
std::optional<ojson> storeIvreg2FirstStageM4b(const ojson& fs, const LastModel& parent,
                                              SessionState& session,
                                              const XtivPanelM4b* xt = nullptr) {
  const std::string endog = fs.value("depvar", std::string());
  const std::string name = fs.value("eqname", std::string());
  if (endog.empty() || name.empty() || !fs.contains("names") || !fs["names"].is_array())
    return engineErrorBlockM4("savefirst: the engine's first stage is incomplete", "engine_error");
  LastModel f = parent;
  f.fitSerial = LastModel().fitSerial;
  f.cobraCmd = "ivreg2_stage";
  f.fitWeight.clear();
  f.fitWtype.clear();
  f.fitWexp.clear();
  f.estHandle.clear();
  f.stataCmd = xt != nullptr ? "xtivreg2" : "ivreg2";
  f.y = endog;
  f.depvar = endog;
  // The regressors as typed (factor/operator tokens intact, as every replay takes
  // them): excluded instruments, then the included exogenous ones.
  f.x = parent.ivInstruments;
  for (const auto& x : parent.ivExog) f.x.push_back(x);
  f.ivEndog.clear();
  f.ivExog.clear();
  f.ivInstruments.clear();
  f.fe.clear();
  f.eVce.reset();
  ojson ct = ojson::array();
  for (const auto& n : fs["names"]) {
    if (!n.is_string()) continue;
    const std::string nm = n.get<std::string>();
    auto num = [&](const char* key) -> ojson {
      return fs.contains(key) && fs[key].is_object() && fs[key].contains(nm) ? fs[key][nm]
                                                                             : ojson(nullptr);
    };
    ct.push_back(ojson{{"name", nm}, {"b", num("coef")}, {"se", num("se")}, {"t", num("tstat")},
                       {"p", num("pvalue")}, {"ci_lo", num("ci_lo")}, {"ci_hi", num("ci_hi")}});
  }
  ojson raw = fs;
  raw["coeftable"] = ct;
  raw["estimator"] = "ivreg2";
  raw.erase("ffirst");
  raw.erase("rss");  // ivreg2's stored first stage posts no e(rss)
  f.result = raw;
  ojson block = cobraToEstimationM4(raw, "feols", &session);
  session.setLastModel(f);
  session.lastEstBlock = block;
  session.attachFitCovariance(raw);
  auto put = [&](const std::string& nm, const char* key) {
    if (fs.contains(key) && fs[key].is_number()) {
      session.eval.setEScalar(nm, fs[key].get<double>());
      session.noteEOnFit(nm);
    }
  };
  put("N", "n_obs");
  put("rmse", "rmse");
  put("df_r", "df_r");
  put("df_m", "df_m");
  put("k_eq", "k_eq");
  auto putS = [&](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  putS("model", "first");
  // ivreg2 posts no weight macros with a stored first stage (its posting has neither
  // e(wtype) nor e(wexp)), whatever weights the stage ran under
  session.eval.eStrings.erase("wtype");
  session.eval.eStrings.erase("wexp");
  if (xt != nullptr) {
    session.eval.setEString("cmd", "xtivreg2");
    auto putD = [&](const std::string& nm, double v) {
      session.eval.setEScalar(nm, v);
      session.noteEOnFit(nm);
    };
    const double dfb = fs.contains("df_m") && fs["df_m"].is_number() ? fs["df_m"].get<double>()
                                                                     : std::nan("");
    putD("N_g", xt->N_g);
    putD("df_a", xt->N_g);
    putD("df_b", dfb);
    // :519-524: FEs with cluster use up no degrees of freedom.
    putD("df_m", xt->clustered ? dfb : xt->N_g + dfb);
    if (fs.contains("rmse") && fs["rmse"].is_number()) putD("sigma_e", fs["rmse"].get<double>());
    putD("g_min", xt->g_min);
    putD("g_avg", xt->g_avg);
    putD("g_max", xt->g_max);
    putS("xtmodel", "fe");
    putS("predict", "xtivreg2_p");
    putS("ivar", xt->ivar);
    putS("tvar", xt->tvar);
  }
  if (parent.vcov == "cluster" && !parent.cluster.empty()) {
    put("N_clust", "n_clusters");
    putS("vce", "robust cluster");
    putS("vcetype", "Robust");
    putS("clustvar", parent.cluster.front());
  } else if (parent.vcov == "hc1") {
    putS("vce", "robust");
    putS("vcetype", "Robust");
  }
  const ojson stored = runEststo(
      name, xt != nullptr ? std::string() : std::string("First-stage regression: ") + endog, session,
      "", false);
  if (stored.is_object() && stored.value("type", std::string()) == "error") return stored;
  // xtivreg2 fits (and stores the stages) on its within-transformed copy of the
  // data, inside `preserve`: the store's `_est_NAME` sample variable goes with that
  // copy, so none is left on the user's data (bank f34c2bf0 `xtivreg2 ..., fe
  // savefirst`: c(k) 37, the 37 the data had before; ivreg2's stages, stored on the
  // data itself, keep theirs).
  if (xt != nullptr) {
    const auto it = session.estimatesModels.find(name);
    if (it != session.estimatesModels.end() && it->second && it->second->esampleVar) {
      auto sm = std::make_shared<SessionState::StoredModel>(*it->second);
      sm->esampleVar = false;
      session.estimatesModelSet(name, std::move(sm));
      (void)runDrop({"_est_" + name}, session);
    }
  }
  return std::nullopt;
}

// Drops `drop` from every per-coefficient map of an iv reply and from its
// coeftable. Used by ivreg2's partial(): by Frisch-Waugh-Lovell the remaining
// coefficients and their standard errors are the full fit's (w2b_estim.log:1013
// ivreg2_partial .1611032742759026 against :1060 ivreg2_ctl .1611032742759016),
// and ivreg2 counts the partialled-out variables in K for every small-sample
// adjustment (its own footnote, :1004-1006), so the full fit's dof are already
// the right ones.
void dropCoefsM4b(ojson& r, const std::set<std::string>& drop) {
  for (const char* key : {"coef", "se", "tstat", "pvalue", "ci_lo", "ci_hi"}) {
    if (!r.contains(key) || !r[key].is_object()) continue;
    for (const auto& name : drop) r[key].erase(name);
  }
  if (r.contains("coeftable") && r["coeftable"].is_array()) {
    ojson kept = ojson::array();
    for (const auto& row : r["coeftable"]) {
      if (row.is_object() && drop.count(row.value("name", std::string()))) continue;
      kept.push_back(row);
    }
    r["coeftable"] = kept;
  }
}

}  // namespace

// Stata's ordered e() name lists after ivregress 2sls, multiway (estimation_results.cpp).
void postENameListsIvregressM4(SessionState& session, const ojson& raw, size_t kEndog);
// ivregress vce(bootstrap): the prefix's run, or nullopt (ivregress_resampling.cpp).
std::optional<ojson> ivregressVceBootstrapM4b(const eval::ParsedCommand& parsed,
                                              SessionState& session);
void installIvregENamesM4(SessionState& session, std::vector<std::string> scalars,
                          std::vector<std::string> macros, std::vector<std::string> missing);

namespace {
// Stata's `ivreg` e() (ivreg.ado: `_regress y endog exog (exog excluded)`, then the
// ado's own macros). The small-sample statistics are regress's: e(df_r) N-K (G-1
// under cluster()), e(rmse) sqrt(RSS/(N-K)), e(F) the Wald F of the slopes with
// the small-sample V, e(mss) = TSS - RSS (negative when the IV fit is worse than
// the mean). Measured (bank af8d994e base, fbf39cf3 robust, eb7250c9 cluster(rep78),
// 4b1e00b3 noconstant): with a constant and e(mss) < 0, e(r2) and e(r2_a) are
// missing and e(F) is posted; under noconstant e(F), e(r2) and e(r2_a) are all
// missing, e(mss) the uncentered model sum of squares. With a constant and e(mss) >= 0
// they are regress's (bank 45a574f9 `... if foreign==0`: e(r2) .012393748433458418 =
// mss/TSS, e(r2_a) 1 - (1-r2)(N-1)/(N-K) = -.0279167), under cluster() too: regress's
// r2_a keeps N-K there (bank b8ed9d5d `regress ..., vce(cluster foreign)`: r2_a
// .27348459, the unclustered value). With fewer clusters than coefficients (G-1 < K)
// _regress's rule holds: e(df_m) is the clustered V's rank less the constant and
// e(F) is missing (fit_detail::fewClustersRankM4; bank 5aa7ac2b, b8ed9d5d).
void postIvregEResultsM4b(SessionState& session, const ojson& raw, const LastModel& lm,
                          const IvParenResult& iv, bool noConstant,
                          const eval::ParsedCommand& parsed) {
  if (!raw.is_object() || lm.esample != LastModel::EsampleState::kColumn) return;
  const auto num = [&raw](const char* k) -> std::optional<double> {
    if (!raw.contains(k) || !raw[k].is_number()) return std::nullopt;
    return raw[k].get<double>();
  };
  const auto N = num("n_obs"), rmseA = num("rmse"), dofR = num("dof_resid"), dfR = num("df_r"),
             chi2 = num("chi2"), chi2df = num("chi2_df");
  if (!N || !rmseA || !dofR || !dfR || !(*dofR > 0)) return;
  // Weights, as _regress takes them: aweight / pweight rescaled to sum to the row count,
  // fweight / iweight as counts (N their sum) (bank 7fd681c9 `[aweight=w]`: rss
  // 2944450115.8 = N rmse^2 on the rescaled weights; 70e3bc00 `[fweight=w]`: N 149).
  std::string wkind;
  if (parsed.weightType.has_value()) {
    const std::string wt = lowerM4(*parsed.weightType);
    wkind = wt.substr(0, 1);
    if (!parsed.weightVar.has_value() || (wkind != "a" && wkind != "p" && wkind != "f" && wkind != "i"))
      return;
  }
  // TSS over e(sample): centred (on the weighted mean) with the constant, uncentred
  // without.
  std::optional<double> tss;
  try {
    Datastore* ds = session.datastore();
    if (ds != nullptr && ds->has(lm.depvar) && ds->dtype(lm.depvar) == "f64" &&
        ds->has(kEsampleColumn) &&
        (wkind.empty() || (ds->has(*parsed.weightVar) && ds->dtype(*parsed.weightVar) == "f64"))) {
      const double* yv = ds->col(lm.depvar).f64();
      const double* mk = ds->col(kEsampleColumn).f64();
      const double* wv = wkind.empty() ? nullptr : ds->col(*parsed.weightVar).f64();
      const double serial = static_cast<double>(lm.esampleSerial);
      double n = 0, sw = 0, sum = 0;
      for (int64_t i = 0; i < ds->nRows(); ++i)
        if (mk[i] == serial && !std::isnan(yv[i])) {
          const double w = wv != nullptr ? wv[i] : 1.0;
          ++n;
          sw += w;
          sum += w * yv[i];
        }
      const bool counts = wkind == "f" || wkind == "i";
      const double nFit = counts ? sw : n;
      if (nFit == *N && n > 0 && sw > 0) {
        const double ybar = noConstant ? 0.0 : sum / sw;
        const double scale = (wkind == "a" || wkind == "p") ? n / sw : 1.0;
        double t = 0;
        for (int64_t i = 0; i < ds->nRows(); ++i)
          if (mk[i] == serial && !std::isnan(yv[i]))
            t += (wv != nullptr ? wv[i] * scale : 1.0) * (yv[i] - ybar) * (yv[i] - ybar);
        tss = t;
      }
    }
  } catch (const std::exception&) {
    return;
  }
  if (!tss) return;
  const double rss = (*rmseA) * (*rmseA) * (*N);
  const double mss = *tss - rss;
  const bool fitR2 = !noConstant && mss >= 0 && *tss > 0;
  const double kRegs = static_cast<double>(iv.endog.size() + iv.exog.size());
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double r2 = fitR2 ? mss / *tss : nan;
  const double r2a = fitR2 ? 1.0 - (1.0 - r2) * (*N - 1.0) / *dofR : nan;
  double F = (!noConstant && chi2 && chi2df && *chi2df > 0) ? *chi2 / *chi2df : nan;
  double dfm = kRegs;
  bool fewClusters = false;
  if (lm.vcov == "cluster") {
    const auto g = num("n_clusters");
    if (!g) return;
    if (const auto rk = fit_detail::fewClustersRankM4(raw, *g, kRegs + (noConstant ? 0.0 : 1.0))) {
      fewClusters = true;
      dfm = std::max(0.0, *rk - (noConstant ? 0.0 : 1.0));
      F = nan;
    }
  }
  if (!noConstant && !fewClusters && std::isnan(F)) return;
  auto put = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  for (const char* gone : {"tss", "ll", "ll_0", "rank"}) session.eval.eScalars.erase(gone);
  const bool clustered = lm.vcov == "cluster";
  std::vector<std::string> scalars;
  if (clustered) scalars.push_back("N_clust");
  for (const char* nm : {"N", "df_m", "df_r", "F", "r2", "rmse", "mss", "rss", "r2_a"})
    scalars.push_back(nm);
  if (clustered) {
    const auto g = num("n_clusters");
    if (!g) return;
    put("N_clust", *g);
  }
  put("N", *N);
  put("df_m", dfm);
  put("df_r", *dfR);
  put("F", F);
  put("r2", r2);
  put("rmse", std::sqrt(rss / *dofR));
  put("mss", mss);
  put("rss", rss);
  put("r2_a", r2a);
  // The ado's macros (ivreg.ado), e(vce)/e(vcetype) only under robust/cluster.
  std::string insts;
  for (const auto& x : iv.exog) insts += (insts.empty() ? "" : " ") + x;
  for (const auto& z : iv.instruments) insts += (insts.empty() ? "" : " ") + z;
  std::string instd;
  for (const auto& e : iv.endog) instd += (instd.empty() ? "" : " ") + e;
  auto putS = [&session](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  putS("insts", insts);
  putS("footnote", "ivreg_footnote");
  putS("title", "Instrumental-variables (2SLS) regression");
  putS("marginsprop", "nolinearize");
  putS("instd", instd);
  putS("properties", "b V");
  putS("model", "iv");
  putS("predict", "regriv_p");
  std::vector<std::string> macros = {"cmd",   "insts",  "footnote", "title",      "marginsprop",
                                     "instd", "depvar", "properties", "model",    "predict"};
  if (lm.vcov == "hc1" || clustered) {
    putS("vcetype", "Robust");
    putS("vce", clustered ? "cluster" : "robust");
    macros.push_back("vcetype");
    macros.push_back("vce");
    if (clustered) {
      if (lm.cluster.empty()) return;
      putS("clustvar", lm.cluster.front());
      macros.push_back("clustvar");
    }
  } else {
    // Stata's default ivreg posts no e(vce): an empty entry (setEString would drop
    // the key, and the reader would then fall back to the engine's `iid`).
    session.eval.eStrings.set("vce", "");
    session.eval.eStrings.set("vcetype", "");
  }
  // ivreg.ado (version 6 code) posts no e(cmdline); the empty entry also keeps the
  // dispatcher's default one (postDefaultCmdline) from being written after this.
  session.eval.eStrings.set("cmdline", "");
  // Any other macro the session holds for this fit is listed after Stata's, so the
  // list stays complete.
  for (const auto& item : session.eval.eStrings.items())
    if (!item.second.empty() && !eval::isReservedStoreKey(item.first) &&
        std::find(macros.begin(), macros.end(), item.first) == macros.end())
      macros.push_back(item.first);
  installIvregENamesM4(session, scalars, macros, {});
}

// ivregress's own e() beside the fit's numbers (ivregress.ado's posting; bank e711c736
// `ivregress 2sls price weight (mpg = length turn)` and every other ivregress cell):
// e(estimator) the method word, e(instd) = e(endog) the instrumented regressors,
// e(exogr) the included exogenous regressors as e(b) names them (`0b.foreign
// 1.foreign` for i.foreign: d21497fc), e(insts) = e(exog) those followed by the
// excluded instruments, e(idtype) `justidentified` / `overidentified` (excluded
// instruments vs instrumented), e(footnote), e(robust_prolog), e(robust_epilog),
// e(marginsprop) `nolinearize`, e(marginsnotok) (2sls `Residuals SCores XBD D`, liml
// and gmm `Residuals SCores`), and the scalars e(k_endog), e(iterations) (0 for 2sls
// and liml, 1 for two-step gmm: bank a9d50251) and e(kappa) (1 for 2sls, liml's
// estimated kappa: bank 447495d2 1.006787; gmm posts none). The instrument macros
// (e(b)'s names are final only after the fit is installed) are posted with the rest of
// the fit's contract (fit_default_e_macros.cpp postStataEContract).
void postIvregressMacrosM4b(SessionState& session, const ojson& raw, const std::string& method,
                            const IvParenResult& iv, const eval::ParsedCommand& parsed,
                            bool noConstant) {
  auto putS = [&session](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  auto putN = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  std::string m = strutil::lower(method);
  if (m != "2sls" && m != "liml" && m != "gmm") return;
  bool gmmIterated = false;
  for (const auto& [k0, v] : parsed.opts) {
    const std::string k = strutil::lower(k0);
    // onestep / igmm (any abbreviation): not two-step, its count is not posted
    if (k.rfind("one", 0) == 0 || (!k.empty() && std::string("igmm").rfind(k, 0) == 0))
      gmmIterated = true;
  }
  putS("estimator", m);
  putS("footnote", "ivreg_footnote");
  putS("robust_prolog", "ivregress_prolog");
  putS("robust_epilog", "ivregress_epilog");
  putS("marginsprop", "nolinearize");
  putS("marginsnotok", m == "2sls" ? "Residuals SCores XBD D" : "Residuals SCores");
  putN("k_endog", static_cast<double>(iv.endog.size()));
  if (m == "2sls") {
    putN("iterations", 0.0);
    putN("kappa", 1.0);
  } else if (m == "liml") {
    putN("iterations", 0.0);
    if (raw.is_object() && raw.contains("kappa") && raw["kappa"].is_number())
      putN("kappa", raw["kappa"].get<double>());
  } else if (!gmmIterated) {
    putN("iterations", 1.0);
  }
  // gmm: e(J) Hansen's statistic with the weight matrix that weighted the estimate,
  // e(W) that weight matrix and e(S) the moment covariance at the final residuals,
  // rows and columns the instruments with _cons after the included exogenous
  // variables (bank a9d50251 `ivregress gmm price weight (mpg=length turn)`: e(J)
  // .70484148, e(W)[1,1] 3.8223e-13 on `weight _cons length turn`, e(S)[1,1] 1.8709e16).
  if (m == "gmm" && raw.is_object() && raw.contains("gmm_J") &&
      raw["gmm_J"].is_number() && raw.contains("gmm_W") && raw.contains("gmm_S")) {
    // The engine sends them in Stata's order and names (the engine's own `_cons`).
    auto toMatrix = [](const ojson& j) -> std::optional<eval::EvalMatrix> {
      if (!j.is_object() || !j.contains("names") || !j.contains("matrix")) return std::nullopt;
      std::vector<std::string> nm;
      for (const auto& s : j["names"]) {
        if (!s.is_string()) return std::nullopt;
        nm.push_back(s.get<std::string>());
      }
      const size_t k = nm.size();
      if (!j["matrix"].is_array() || j["matrix"].size() != k) return std::nullopt;
      eval::EvalMatrix mtx;
      mtx.rownames = nm;
      mtx.colnames = nm;
      for (const auto& row : j["matrix"]) {
        if (!row.is_array() || row.size() != k) return std::nullopt;
        std::vector<double> r;
        for (const auto& v : row) r.push_back(v.is_number() ? v.get<double>() : std::nan(""));
        mtx.data.push_back(std::move(r));
      }
      return mtx;
    };
    auto putX = [&session](const std::string& nm, eval::EvalMatrix mtx) {
      auto& store = session.eval.eMatrices;
      store.erase(std::remove_if(store.begin(), store.end(),
                                 [&nm](const auto& p) { return p.first == nm; }),
                  store.end());
      store.emplace_back(nm, std::move(mtx));
      session.noteEOnFit(nm);
    };
    auto W = toMatrix(raw["gmm_W"]);
    auto S = toMatrix(raw["gmm_S"]);
    if (W && S) {
      putN("J", raw["gmm_J"].get<double>());
      putX("W", std::move(*W));
      putX("S", std::move(*S));
    }
  }
  // e(V_modelbased) after a one-way robust/cluster 2SLS fit: (Xhat'Xhat)^-1, the same
  // under `small` (bank 4ea6b15d vce(robust): V_modelbased[1,1] .0395392 = the default
  // fit's e(V)[1,1] 1229000.4 / (rss/N); 5e3f92c1 small equal to f4e7cb42), as the
  // engine's `e_Vmb`, resolved on e(V)'s stripe when read (macro_matrices.cpp).
  // liml: the k-class bread {X'(I-κM_Z)X}^-1, unscaled (bank ed138da9 `ivregress liml
  // wage ttl_exp (tenure = age hours), vce(cluster industry)`, 9b0d511c vce(robust)),
  // with no e(rank_mb).
  if ((m == "2sls" || m == "liml") && raw.is_object() && raw.contains("e_Vmb") &&
      raw["e_Vmb"].is_object() && session.lastEstBlock.has_value() &&
      session.lastEstBlock->is_object()) {
    (*session.lastEstBlock)["e_Vmb"] = raw["e_Vmb"];
    // e(rank_mb): its rank, the full column count of this unpenalised fit (bank
    // 4ea6b15d 3; abbf51ac noconstant 2)
    if (m == "2sls" && raw["e_Vmb"].contains("names") && raw["e_Vmb"]["names"].is_array())
      putN("rank_mb", static_cast<double>(raw["e_Vmb"]["names"].size()));
  }
  // The model test. `small`: the F form, the Wald statistic of the slopes on the
  // small-sample V over its df, and no e(chi2) (bank b093f0fc `..., small`: e(F)
  // 3.6360595, e(df_r) 71, no e(chi2)); otherwise the Wald chi2. 2sls runs that test
  // whatever the constant (bank abbf51ac `2sls ..., noconstant small vce(robust)`: e(F)
  // 252.77; 5b3a8e84 `noconstant`: e(chi2) 489.76), while liml and gmm hand
  // `noconstant` on to it and then post neither statistic. gmm's e(F) is not posted:
  // this build's gmm V is not the small-sample one, so its F would not be Stata's.
  const bool small = raw.is_object() && raw.contains("small") && raw["small"].is_boolean() &&
                     raw["small"].get<bool>();
  if ((m == "liml" || m == "gmm") && noConstant) {
    session.eval.eScalars.erase("chi2");
  } else if (small) {
    session.eval.eScalars.erase("chi2");
    if (m != "gmm" && raw.contains("chi2") && raw["chi2"].is_number() && raw.contains("chi2_df") &&
        raw["chi2_df"].is_number() && raw["chi2_df"].get<double>() > 0)
      putN("F", raw["chi2"].get<double>() / raw["chi2_df"].get<double>());
  }
}

// ivregress `first`'s stored first stages (see the call site): each stage's b and V in
// its listed order, the variable name made a Stata name (strtoname: anything but a
// letter, digit or underscore becomes `_`). Nothing is posted if a stage lacks its V.
void postIvregressFirstMatricesM4b(SessionState& session, const ojson& stages) {
  std::vector<std::pair<std::string, eval::EvalMatrix>> out;
  std::string list;
  for (const auto& fs : stages) {
    const std::string dv = fs.value("depvar", std::string());
    if (dv.empty() || !fs.contains("e_V") || !fs["e_V"].is_object() || !fs.contains("coef") ||
        !fs["coef"].is_object())
      return;
    std::string var = dv;
    for (char& c : var)
      if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) c = '_';
    const ojson& ev = fs["e_V"];
    std::vector<std::string> vn;
    for (const auto& s : ev.value("names", ojson::array()))
      if (s.is_string()) vn.push_back(s.get<std::string>());
    if (!ev.contains("matrix") || !ev["matrix"].is_array() || ev["matrix"].size() != vn.size())
      return;
    std::vector<std::string> names;
    for (const auto& s : fs.value("names", ojson::array()))
      if (s.is_string()) names.push_back(s.get<std::string>());
    std::vector<size_t> idx;
    for (const auto& nm : names) {
      const auto it = std::find(vn.begin(), vn.end(), nm);
      if (it == vn.end() || !fs["coef"].contains(nm) || !fs["coef"][nm].is_number()) return;
      idx.push_back(static_cast<size_t>(it - vn.begin()));
    }
    eval::EvalMatrix b, V;
    b.rownames = {"y1"};
    b.data.emplace_back();
    for (size_t a = 0; a < names.size(); ++a) {
      const std::string col = var + ":" + (names[a] == "(intercept)" ? "_cons" : names[a]);
      b.colnames.push_back(col);
      V.colnames.push_back(col);
      V.rownames.push_back(col);
      b.data[0].push_back(fs["coef"][names[a]].get<double>());
      std::vector<double> row;
      for (size_t c = 0; c < names.size(); ++c) {
        const ojson& v = ev["matrix"][idx[a]][idx[c]];
        row.push_back(v.is_number() ? v.get<double>() : std::nan(""));
      }
      V.data.push_back(std::move(row));
    }
    out.emplace_back("b_" + var, std::move(b));
    out.emplace_back("V_" + var, std::move(V));
    list += (list.empty() ? "" : " ") + var;
  }
  auto& store = session.eval.eMatrices;
  for (auto& [nm, mtx] : out) {
    const std::string key = nm;
    store.erase(std::remove_if(store.begin(), store.end(),
                               [&key](const auto& p) { return p.first == key; }),
                store.end());
    store.emplace_back(key, std::move(mtx));
    session.noteEOnFit(key);
  }
  session.eval.setEString("first", list);
  session.noteEOnFit("first");
}

// ivregress 2sls's absorb() bookkeeping (Stata 19; bank 0b7a672b `ivregress 2sls price
// weight (mpg = length turn), absorb(rep78)`): the 1 x k matrices e(kabsorb) (row
// `absvar`, each absorbed variable's levels), e(dfabsorb) (row `df`, levels - 1) and
// e(ksingle) (row `singletons`, its single-row levels), columns named by the absorbed
// variables; e(adjdf) 1 under `dfabsorb`, else 0, e(dfabsorb) then the engine's
// per-variable df (absorbed_df: the second of two variables net of the components its
// levels share with the first's), e(converged) 1, the projection settings
// e(map_iterate) 50 and e(map_tolerance) 1e-8 (absorb()'s defaults), e(map_log) `0` and
// e(map_method) = e(apm) `projection` for one absorbed variable (no iteration), `1`,
// `halperin` and e(map_apcrit) `max` for several; e(datasignaturevars) the depvar, the
// instrumented, exogenous and excluded variables and the absorbed ones.
// The parsed absorb() of `ivregress 2sls` (_parse_absorb): the terms as the engine's
// --fe entries and e(absvar) words, and the projection settings the user gave.
struct IvAbsorbSpecM4b {
  std::vector<std::string> terms;
  std::string method = "halperin";
  double tol = 1e-8, iter = 50;
  bool nolog = false, dfabsorb = false;
  std::string apcrit = "max";
  std::vector<std::string> notes;  // drawn above the table
  // The terms as typed (after `##` and duplicates), before a bare slope term is dropped:
  // the count Stata's settings and messages go by.
  size_t parsedTerms = 0;
  // "absorbed term c.x is collinear with c.x#cat; term will be dropped.", drawn after
  // the collinearity notes of the regressors and instruments.
  std::vector<std::string> dropNotes;
};

// `absorb(varlist_abs [, halperin | cimmino iterate(#) tolerance(#) nolog dfabsorb
// apcriterion(max|mean)])` together with the same settings given as ivregress options
// (`topOpts`, which ivregress appends to absorb()'s own). A term is a categorical
// variable (`v`, `i.v`, `ibn.v`), categorical variables interacted (`a#b`, one
// absorbed variable of their combinations), or a slope term with `c.` parts
// (`cat#c.x`, `c.x`); `a##b` is `a b a#b`. Its name, as e(absvar) lists it, puts the
// continuous parts first and sorts each kind (_hdfe_absorb_variables). The checks and
// return codes are _parse_absorb's.
std::optional<ojson> parseIvregressAbsorbM4b(
    const std::string& raw, const std::vector<std::pair<std::string, eval::OptValue>>& topOpts,
    SessionState& session, IvAbsorbSpecM4b* out) {
  const long long comma = eval::findUnquotedComma(raw);
  const std::string vlist = trimM4(comma >= 0 ? raw.substr(0, static_cast<size_t>(comma)) : raw);
  const std::string inner = comma >= 0 ? trimM4(raw.substr(static_cast<size_t>(comma) + 1)) : std::string();
  auto incorrect = []() { return stataRefusalM4b("Option absorb() incorrectly specified.", 198); };
  auto abbrev = [](const std::string& k, const char* full, size_t minLen) {
    const std::string f(full);
    return k.size() >= minLen && k.size() <= f.size() && f.compare(0, k.size(), k) == 0;
  };
  // absorb()'s own options, then ivregress's (the later wins)
  std::vector<std::pair<std::string, eval::OptValue>> opts;
  {
    size_t i = 0;
    while (i < inner.size()) {
      while (i < inner.size() && (std::isspace(static_cast<unsigned char>(inner[i])) || inner[i] == ',')) ++i;
      if (i >= inner.size()) break;
      const size_t ks = i;
      while (i < inner.size() && (std::isalnum(static_cast<unsigned char>(inner[i])) || inner[i] == '_')) ++i;
      if (i == ks) return incorrect();
      const std::string key = lowerM4(inner.substr(ks, i - ks));
      eval::OptValue v;
      v.isBool = true;
      if (i < inner.size() && inner[i] == '(') {
        int depth = 1;
        const size_t vs = ++i;
        while (i < inner.size() && depth > 0) {
          if (inner[i] == '(') ++depth;
          else if (inner[i] == ')') --depth;
          if (depth > 0) ++i;
        }
        if (depth > 0) return incorrect();
        v.isBool = false;
        v.strValue = trimM4(inner.substr(vs, i - vs));
        ++i;
      }
      opts.emplace_back(key, v);
    }
  }
  bool halperin = false, cimmino = false;
  std::optional<std::string> tolS, iterS, apS;
  auto take = [&](const std::string& k, const eval::OptValue& v, bool top) -> std::optional<ojson> {
    if (!top && v.isBool && abbrev(k, "halperin", 3)) halperin = true;
    else if (!top && v.isBool && abbrev(k, "cimmino", 3)) cimmino = true;
    else if (!v.isBool && abbrev(k, "iterate", 4)) iterS = v.strValue;
    else if (!v.isBool && abbrev(k, "tolerance", 3)) tolS = v.strValue;
    else if (!v.isBool && abbrev(k, "apcriterion", 6)) apS = v.strValue;
    else if (v.isBool && (top ? abbrev(k, "nolog", 4) : k == "nolog")) out->nolog = true;
    else if (v.isBool && abbrev(k, "dfabsorb", 5)) out->dfabsorb = true;
    else if (!top && v.isBool && (k == "map" || k == "apmethod")) {
      // undocumented: the iterative code even for one term; PIET's projection is exact
    } else if (!top) {
      return incorrect();
    }
    return std::nullopt;
  };
  for (const auto& [k, v] : opts)
    if (auto e = take(k, v, false)) return e;
  for (const auto& [k0, v] : topOpts)
    if (auto e = take(lowerM4(k0), v, true)) return e;
  if (halperin && cimmino)
    return stataRefusalM4b("only one of halperin or cimmino can be specified in option absorb()", 184);
  if (cimmino) out->method = "cimmino";
  if (tolS) {
    char* end = nullptr;
    const double t = std::strtod(tolS->c_str(), &end);
    if (tolS->empty() || end == nullptr || *end != '\0' || !(t >= 0))
      return stataRefusalM4b("option tolerance(#) requires a nonnegative number", 198);
    out->tol = t;
  }
  if (iterS) {
    char* end = nullptr;
    const long long it = std::strtoll(iterS->c_str(), &end, 10);
    if (iterS->empty() || end == nullptr || *end != '\0' || it < 0)
      return stataRefusalM4b("option iterate(#) requires a nonnegative integer", 198);
    out->iter = static_cast<double>(it);
  }
  if (apS) {
    const std::vector<std::string> w = splitTokensM4(*apS);
    bool mx = false, mn = false;
    for (const auto& t : w) {
      if (t == "max") mx = true;
      else if (t == "mean") mn = true;
      else return stataRefusalM4b("option apcriterion() requires one of max or mean", 198);
    }
    if (mx && mn) return stataRefusalM4b("option apcriterion() requires one of max or mean", 184);
    out->apcrit = mn ? "mean" : "max";
  }

  // the terms
  Datastore* ds = session.datastore();
  auto resolve = [&](const std::string& nm, std::string* res) -> std::optional<ojson> {
    loops::VarlistExpandResult ex = loops::expandVarlist(nm, session);
    if (ex.isError || ex.tokens.size() != 1 || ds == nullptr || !ds->has(ex.tokens[0]))
      return stataRefusalM4b("variable " + nm + " not found", 111);
    *res = ex.tokens[0];
    return std::nullopt;
  };
  std::vector<std::string> toks;
  for (const auto& t : splitTokensM4(vlist)) {
    const size_t dd = t.find("##");
    if (dd == std::string::npos) {
      toks.push_back(t);
      continue;
    }
    const std::string a = t.substr(0, dd), b = t.substr(dd + 2);
    if (a.empty() || b.empty() || b.find('#') != std::string::npos || a.find('#') != std::string::npos)
      return engineErrorBlockM4("absorb() with a ## term of more than two parts is not implemented in "
                                "this version of PIET.",
                                "unsupported_option");
    toks.insert(toks.end(), {a, b, a + "#" + b});
  }
  if (toks.empty()) return incorrect();
  for (const auto& t : toks) {
    std::vector<std::string> fac, con;
    size_t b = 0;
    const bool interaction = t.find('#') != std::string::npos;
    while (b <= t.size()) {
      size_t e = t.find('#', b);
      if (e == std::string::npos) e = t.size();
      std::string part = t.substr(b, e - b);
      b = e + 1;
      if (part.empty()) return incorrect();
      bool cont = false;
      const size_t dot = part.find('.');
      if (dot != std::string::npos) {
        const std::string op = lowerM4(part.substr(0, dot));
        if (op == "c") cont = true;
        else if (op != "i" && op != "ibn")
          return stataRefusalM4b("option absorb() incorrectly specified: operator " + part.substr(0, dot) +
                                     ". not allowed",
                                 198);
        part = part.substr(dot + 1);
      }
      std::string v;
      if (auto e2 = resolve(part, &v)) return e2;
      const bool isStr = ds->col(v).dtype == cecon::DType::Factor;
      if (isStr && (cont || interaction))
        return stataRefusalM4b("option absorb() incorrectly specified: string variable " + v + " not allowed",
                               109);
      (cont ? con : fac).push_back(v);
    }
    std::sort(fac.begin(), fac.end());
    std::sort(con.begin(), con.end());
    std::string name;
    for (const auto& c : con) name += (name.empty() ? "c." : "#c.") + c;
    for (const auto& f : fac) name += (name.empty() ? "" : "#") + f;
    if (std::find(out->terms.begin(), out->terms.end(), name) == out->terms.end()) out->terms.push_back(name);
  }
  // One term needs no iteration: the method, tolerance(), iterate() and dfabsorb are
  // ignored, each with _parse_absorb's note.
  if (out->terms.size() == 1) {
    if (halperin || cimmino)
      out->notes.push_back("note: an iterative algorithm is not required when a single variable is "
                           "absorbed; absorb() option " + out->method + " ignored.");
    const std::string which = tolS && iterS ? "options tolerance() and iterate()"
                              : tolS        ? "option tolerance()"
                              : iterS       ? "option iterate()"
                                            : "";
    if (!which.empty())
      out->notes.push_back("note: an iterative algorithm is not required when a single variable is "
                           "absorbed; " + which + " ignored.");
    if (out->dfabsorb) out->notes.push_back("note: option dfabsorb ignored with one absorbed variable.");
  }
  // A bare slope term (`c.x`) beside a term with the same continuous part and a
  // categorical one (`c.x#cat`) lies in that term's span: the absorbing code drops it,
  // with a note for each such term (`rep78##c.length` keeps `rep78` and
  // `c.length#rep78`).
  out->parsedTerms = out->terms.size();
  auto split = [](const std::string& t, bool* hasFac) {
    std::string cont;
    *hasFac = false;
    size_t b = 0;
    while (b <= t.size()) {
      size_t e = t.find('#', b);
      if (e == std::string::npos) e = t.size();
      const std::string part = t.substr(b, e - b);
      if (part.rfind("c.", 0) == 0) cont += (cont.empty() ? "" : "#") + part;
      else *hasFac = true;
      b = e + 1;
    }
    return cont;
  };
  std::vector<char> dropTerm(out->terms.size(), 0);
  for (size_t i = 0; i < out->terms.size(); ++i) {
    bool facI = false;
    const std::string contI = split(out->terms[i], &facI);
    if (facI || contI.empty()) continue;
    for (size_t j = 0; j < out->terms.size(); ++j) {
      bool facJ = false;
      if (j == i || split(out->terms[j], &facJ) != contI || !facJ) continue;
      out->dropNotes.push_back("note: absorbed term " + out->terms[i] + " is collinear with " +
                               out->terms[j] + "; term will be dropped.");
      dropTerm[i] = 1;
    }
  }
  std::vector<std::string> keptTerms;
  for (size_t i = 0; i < out->terms.size(); ++i)
    if (!dropTerm[i]) keptTerms.push_back(out->terms[i]);
  out->terms = std::move(keptTerms);
  return std::nullopt;
}

void postIvregressAbsorbM4b(SessionState& session, const ojson& raw, const LastModel& lm,
                            const IvParenResult& iv, bool dfabsorbOpt, const IvAbsorbSpecM4b& spec) {
  if (!raw.is_object() || !raw.contains("absorb_meanshift") || !raw.contains("absorbed") ||
      !raw["absorbed"].is_object())
    return;
  auto putS = [&session](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  auto putN = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  auto putX = [&session](const std::string& nm, eval::EvalMatrix mtx) {
    auto& store = session.eval.eMatrices;
    store.erase(std::remove_if(store.begin(), store.end(),
                               [&nm](const auto& p) { return p.first == nm; }),
                store.end());
    store.emplace_back(nm, std::move(mtx));
    session.noteEOnFit(nm);
  };
  const ojson& lev = raw["absorbed"];
  const ojson single = raw.contains("absorbed_singletons") && raw["absorbed_singletons"].is_object()
                           ? raw["absorbed_singletons"]
                           : ojson::object();
  eval::EvalMatrix kabs, dfabs, ksing;
  kabs.rownames = {"absvar"};
  dfabs.rownames = {"df"};
  ksing.rownames = {"singletons"};
  kabs.data = dfabs.data = ksing.data = {{}};
  // The column names as Stata's absorb code writes them (_hdfe_map.mata): `#` becomes
  // `_`; in the first term `.` does too (`c.length#rep78` -> c_length_rep78), in the
  // later ones the `c.` is dropped (`length_rep78`).
  auto stripeName = [](const std::string& term, bool first) {
    std::string s;
    for (char ch : term) s += ch == '#' ? '_' : ch;
    if (first) {
      for (char& ch : s)
        if (ch == '.') ch = '_';
      return s;
    }
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
      if (s.compare(i, 2, "c.") == 0) {
        ++i;
        continue;
      }
      out += s[i];
    }
    return out;
  };
  for (const auto& f : lm.fe) {
    if (!lev.contains(f) || !lev[f].is_number()) return;
    const double L = lev[f].get<double>();
    const std::string cn = stripeName(f, kabs.colnames.empty());
    kabs.colnames.push_back(cn);
    dfabs.colnames.push_back(cn);
    ksing.colnames.push_back(cn);
    kabs.data[0].push_back(L);
    const bool engineDf = raw.contains("absorbed_df") && raw["absorbed_df"].is_object() &&
                          raw["absorbed_df"].contains(f) && raw["absorbed_df"][f].is_number();
    dfabs.data[0].push_back(engineDf ? raw["absorbed_df"][f].get<double>() : L - 1.0);
    ksing.data[0].push_back(single.contains(f) && single[f].is_number() ? single[f].get<double>()
                                                                       : 0.0);
  }
  putX("kabsorb", std::move(kabs));
  putX("dfabsorb", std::move(dfabs));
  putX("ksingle", std::move(ksing));
  // The settings as ivregress posts them: iterate() and tolerance() as given (or 50 and
  // 1e-8) whatever the terms; with one term no iteration (map_log 0, method
  // `projection`, no map_apcrit); with several the method, the log switch and the
  // criterion. PIET's projection is exact, so e(converged) is 1 and the settings
  // stop nothing early (coordinator ruling under R2).
  // (counted as typed: a bare slope term dropped beside `c.x#cat` still counts)
  const bool several = std::max(spec.parsedTerms, lm.fe.size()) > 1;
  putN("adjdf", dfabsorbOpt && several ? 1.0 : 0.0);
  putN("converged", 1.0);
  putN("map_iterate", spec.iter);
  putN("map_tolerance", spec.tol);
  // (_parse_absorb: `set iterlog off` turns the log off as nolog does)
  const std::string* iterlog = session.eval.globals.find(std::string(kSetMarkerPrefix) + "iterlog");
  const bool iterlogOff = iterlog != nullptr && *iterlog == "off";
  putS("map_log", several && !spec.nolog && !iterlogOff ? "1" : "0");
  putS("map_method", several ? spec.method : "projection");
  putS("apm", several ? spec.method : "projection");
  if (several) putS("map_apcrit", spec.apcrit);
  // e(datasignaturevars): plain variable names only (an operator would need Stata's
  // fvrevar rewriting, not claimed here).
  std::vector<std::string> sig{lm.depvar};
  for (const auto* lst : {&iv.endog, &iv.exog, &iv.instruments, &lm.fe})
    for (const auto& v : *lst) sig.push_back(v);
  std::string sv;
  Datastore* ds = session.datastore();
  for (const auto& v : sig) {
    if (ds == nullptr || v.empty() || v.find_first_of(".#()*?~-") != std::string::npos ||
        !ds->has(v))
      return;
    sv += (sv.empty() ? "" : " ") + v;
  }
  putS("datasignaturevars", sv);
}
}  // namespace

double chi2UpperTailIntegerDf(double df, double x);  // postestimation/likelihood_ratio_test.cpp

namespace {
// ivreg2's e() contract for a 2SLS fit (ivreg2, method identified from its
// documentation and the bank's stored results; bank a7117e73 iid, eacbe232 robust,
// eacd5824 cluster(rep78), 135149f2 small, f2098361 noconstant). Computed here from
// the fitted e(b) over e(sample):
//  * fit: rss, yy = y'y, yyc = centred y'y, mss = yyc - rss (yy - rss without a
//    constant), r2c = 1 - rss/yyc, r2u = 1 - rss/yy, r2 = r2c (r2u without a constant),
//    r2_a = 1 - (1-r2)(N-1)/(N-K) (N/(N-K) without a constant), ll =
//    -N/2 (1 + ln 2pi + ln(rss/N)); df_m = Fdf1 = K - cons; df_r = N - K (clusters - 1);
//  * F from the Wald chi2 of the slopes on e(V): chi2/Fdf1 (N-K)/N, cluster
//    chi2/Fdf1 (M-1)/M (N-K)/(N-1), small chi2/Fdf1; Fp = Ftail(Fdf1, df_r, F);
//  * S, the covariance of the moments Z'u/N: sigma2 Z'Z/N (sigma2 = rss/N), robust
//    sum u_i^2 z_i z_i'/N, cluster sum_g (Z_g'u_g)(Z_g'u_g)'/N; W = inv(sigma2 Z'Z/N),
//    the 2SLS weight; j = the Sargan statistic u'Pz u/sigma2 (iid; also e(sargan)) or
//    Hansen's J from the two-step efficient GMM fit on S (robust/cluster);
//  * the canonical correlations of the endogenous regressors and the excluded
//    instruments with the included ones (and the constant) partialled out: e(ccev)
//    their squares in descending order, e(cdev) = ccev/(1-ccev), e(cd) the last;
//    under iid e(idstat) = N min(ccev), e(iddf) = L - K + 1;
//  * condxx/condzz the 2-norm condition numbers of X'X and Z'Z; ranks K and L.
// Posted only when every variable is a plain numeric column, no weights, no
// partial(), one or no cluster variable. ivreg2 leaves its last `_ms_parse_parts`
// (the last excluded instrument) in r().
struct Ivreg2ContractIn {
  std::string depvar, clusterVar;
  std::vector<std::string> endog, exog, exexog;
  bool cons = true, small = false;
  bool firstStats = false;  // first, ffirst or savefirst: the AR and SW statistics
  bool first = false;       // `first`
  std::string vce;  // iid | hc1 | cluster
  // xtivreg2, fe: the data are within-transformed over `ivar` and ivreg2 runs with
  // dofminus(N_g) (a large-sample adjustment: sigma2 = rss/(N-dofminus), df_r and r2_a
  // lose dofminus, the identification statistics use N-dofminus).
  std::string ivar;
  double dofminus = 0;
  std::string version = "04.1.12";
  std::string predict = "ivreg2_p";
  // the engine's Kleibergen-Paap rk LM and Wald F of the within fit (xtivreg2 robust /
  // cluster, one endogenous regressor), rescaled to ivreg2's dofminus conventions
  double kpLm = std::nan(""), kpWaldF = std::nan("");
  // ivreghdfe: its own tags, and with absorb() the absorbed factors partialled out
  // (sdofminus = their degrees of freedom, or 1 for the constant when every one is
  // nested in a cluster variable), plus reghdfe's dof bookkeeping (dofTable rows K, M,
  // K-M, inexact, nested)
  std::string ivreg2cmd = "ivreg2";
  std::vector<std::string> fe;
  double sdofminus = 0;
  std::vector<std::vector<double>> dofTable;
  bool hdfeTags = false;  // ivreghdfe's r(mcmethod) instead of ivreg2's r(name)/r(type)
  // excluded instruments dropped as collinear: `exexog` holds the ones kept, these the
  // list as typed and the dropped ones (e(collin); o.-marked in e(exexog0)/e(insts0))
  std::vector<std::string> exexogTyped, exexogDropped;
};

double symCond(const std::vector<std::vector<double>>& A) {
  const int n = static_cast<int>(A.size());
  std::vector<double> a(static_cast<size_t>(n) * n), w, z;
  for (int i = 0; i < n; ++i)
    for (int j = 0; j < n; ++j) a[static_cast<size_t>(j) * n + i] = A[i][j];
  if (piet::lapack::dsyevrVAL(n, std::move(a), 0.0, w, z) != 0 || w.empty() || !(w.front() > 0))
    return std::nan("");
  return w.back() / w.front();
}

bool postIvreg2ContractM4b(SessionState& session, const LastModel& lm, Ivreg2ContractIn in,
                           ojson* block) {
  using Mat = std::vector<std::vector<double>>;
  const auto rows = est_detail::esampleRowsM4(session, lm);
  if (!rows.has_value() || rows->empty()) return false;
  const auto ebA = session.eval.resolveEMatrixFor("b", eval::EvalSession::EReader::kCopy);
  const auto eVA = session.eval.resolveEMatrixFor("V", eval::EvalSession::EReader::kCopy);
  if (!ebA.matrix.has_value() || !eVA.matrix.has_value() || ebA.matrix->data.size() != 1)
    return false;
  const eval::EvalMatrix* eb = &*ebA.matrix;
  const eval::EvalMatrix* eV = &*eVA.matrix;
  const std::vector<std::string>& bn = eb->colnames;
  const size_t K = bn.size();
  // the constant: the fit's own e(b) says whether it has one
  in.cons = !bn.empty() && bn.back() == "_cons";
  // e(b): endog, then exog, then _cons
  std::vector<std::string> xNames = in.endog;
  for (const auto& x : in.exog) xNames.push_back(x);
  if (in.cons) xNames.push_back("_cons");
  if (xNames != bn || eV->data.size() != K) return false;
  std::vector<std::string> zNames = in.exexog;
  for (const auto& x : in.exog) zNames.push_back(x);
  const size_t L = zNames.size() + (in.cons ? 1 : 0);
  const size_t N = rows->size();
  if (L < K || N <= L) return false;
  auto col = [&session](const std::string& v) { return est_detail::f64ColumnM4(session, v); };
  const double* yc = col(in.depvar);
  if (yc == nullptr) return false;
  std::vector<const double*> xc, zc;
  for (size_t j = 0; j + (in.cons ? 1 : 0) < K; ++j) {
    xc.push_back(col(bn[j]));
    if (xc.back() == nullptr) return false;
  }
  for (const auto& z : zNames) {
    zc.push_back(col(z));
    if (zc.back() == nullptr) return false;
  }
  const double* cc = nullptr;
  if (in.vce == "cluster") {
    cc = col(in.clusterVar);
    if (cc == nullptr) return false;
  }
  // the data over e(sample)
  Mat X(N, std::vector<double>(K, 1.0)), Z(N, std::vector<double>(L, 1.0));
  std::vector<double> y(N);
  for (size_t i = 0; i < N; ++i) {
    const int64_t r = (*rows)[i];
    y[i] = yc[r];
    for (size_t j = 0; j < xc.size(); ++j) X[i][j] = xc[j][r];
    for (size_t j = 0; j < zc.size(); ++j) Z[i][j] = zc[j][r];
  }
  std::vector<std::string> groupVars = in.fe;
  if (!in.ivar.empty()) groupVars = {in.ivar};
  if (!groupVars.empty()) {
    // the within transform: each variable less its projection on the absorbed factors
    // over e(sample). One factor is its group means, exactly. Two or more solve the
    // normal equations D'D a = D'v of the stacked indicator design D by conjugate
    // gradients preconditioned with the group counts (alternating projections alone
    // crawl on weakly connected factors); the residual D'(v - Da) over the counts is
    // the group means of the transformed column, iterated to below 1e-14 of its scale.
    if (in.cons) return false;
    std::vector<std::vector<int32_t>> codes;  // per factor, the row's level
    std::vector<std::vector<double>> counts;  // per factor, the level's row count
    for (const auto& g : groupVars) {
      const double* ic = col(g);
      if (ic == nullptr) return false;
      std::map<double, int32_t> level;
      for (size_t i = 0; i < N; ++i) level.emplace(ic[(*rows)[i]], 0);
      int32_t nl = 0;
      for (auto& kv : level) kv.second = nl++;
      codes.emplace_back(N);
      counts.emplace_back(static_cast<size_t>(nl), 0.0);
      for (size_t i = 0; i < N; ++i) {
        const int32_t c = level.find(ic[(*rows)[i]])->second;
        codes.back()[i] = c;
        counts.back()[static_cast<size_t>(c)] += 1.0;
      }
    }
    const size_t F = codes.size();
    std::vector<double> v(N);
    // group sums of a row vector, per factor
    auto groupSums = [&](const std::vector<double>& r, std::vector<std::vector<double>>& s) {
      for (size_t f = 0; f < F; ++f) {
        s[f].assign(counts[f].size(), 0.0);
        for (size_t i = 0; i < N; ++i) s[f][static_cast<size_t>(codes[f][i])] += r[i];
      }
    };
    // the row vector D a
    auto expand = [&](const std::vector<std::vector<double>>& a, std::vector<double>& r) {
      r.assign(N, 0.0);
      for (size_t f = 0; f < F; ++f)
        for (size_t i = 0; i < N; ++i) r[i] += a[f][static_cast<size_t>(codes[f][i])];
    };
    bool converged = true;
    auto demean = [&]() {
      double scale = 0;
      for (double x : v) scale = std::max(scale, std::fabs(x));
      if (!(scale > 0)) return;
      if (F == 1) {
        std::vector<std::vector<double>> s(1);
        groupSums(v, s);
        for (size_t i = 0; i < N; ++i)
          v[i] -= s[0][static_cast<size_t>(codes[0][i])] / counts[0][static_cast<size_t>(codes[0][i])];
        return;
      }
      const double tol = 1e-14 * scale;
      std::vector<std::vector<double>> a(F), r(F), z(F), p(F), q(F);
      for (size_t f = 0; f < F; ++f) a[f].assign(counts[f].size(), 0.0);
      groupSums(v, r);  // residual of the normal equations at a = 0
      auto meanMax = [&](const std::vector<std::vector<double>>& rr) {
        double m = 0;
        for (size_t f = 0; f < F; ++f)
          for (size_t l = 0; l < rr[f].size(); ++l) m = std::max(m, std::fabs(rr[f][l] / counts[f][l]));
        return m;
      };
      double rz = 0;
      for (size_t f = 0; f < F; ++f) {
        z[f].resize(r[f].size());
        for (size_t l = 0; l < r[f].size(); ++l) {
          z[f][l] = r[f][l] / counts[f][l];
          rz += r[f][l] * z[f][l];
        }
        p[f] = z[f];
      }
      std::vector<double> dp;
      const int maxit = 100000;
      int it = 0;
      for (; it < maxit && meanMax(r) > tol && rz > 0; ++it) {
        expand(p, dp);
        groupSums(dp, q);
        double pq = 0;
        for (size_t f = 0; f < F; ++f)
          for (size_t l = 0; l < p[f].size(); ++l) pq += p[f][l] * q[f][l];
        if (!(pq > 0)) break;
        const double alpha = rz / pq;
        double rzNew = 0;
        for (size_t f = 0; f < F; ++f)
          for (size_t l = 0; l < p[f].size(); ++l) {
            a[f][l] += alpha * p[f][l];
            r[f][l] -= alpha * q[f][l];
            z[f][l] = r[f][l] / counts[f][l];
            rzNew += r[f][l] * z[f][l];
          }
        const double beta = rzNew / rz;
        rz = rzNew;
        for (size_t f = 0; f < F; ++f)
          for (size_t l = 0; l < p[f].size(); ++l) p[f][l] = z[f][l] + beta * p[f][l];
      }
      std::vector<double> da;
      expand(a, da);
      for (size_t i = 0; i < N; ++i) v[i] -= da[i];
      // the recursive residual drifts from the true one: confirm on the transformed column
      std::vector<std::vector<double>> chk(F);
      groupSums(v, chk);
      if (meanMax(chk) > 1e-10 * scale) converged = false;
    };
    for (size_t i = 0; i < N; ++i) v[i] = y[i];
    demean();
    for (size_t i = 0; i < N; ++i) y[i] = v[i];
    for (size_t j = 0; j < K; ++j) {
      for (size_t i = 0; i < N; ++i) v[i] = X[i][j];
      demean();
      for (size_t i = 0; i < N; ++i) X[i][j] = v[i];
    }
    for (size_t j = 0; j < L; ++j) {
      for (size_t i = 0; i < N; ++i) v[i] = Z[i][j];
      demean();
      for (size_t i = 0; i < N; ++i) Z[i][j] = v[i];
    }
    if (!converged) return false;
  }
  const double sdm = in.sdofminus;
  const double dm = in.dofminus;
  const std::vector<double>& b = eb->data[0];
  std::vector<double> u(N);
  double rss = 0, yy = 0, ysum = 0;
  for (size_t i = 0; i < N; ++i) {
    double xb = 0;
    for (size_t j = 0; j < K; ++j) xb += X[i][j] * b[j];
    u[i] = y[i] - xb;
    rss += u[i] * u[i];
    yy += y[i] * y[i];
    ysum += y[i];
  }
  const double Nd = static_cast<double>(N), Kd = static_cast<double>(K), Ld = static_cast<double>(L);
  double yyc = 0;
  for (size_t i = 0; i < N; ++i) yyc += (y[i] - ysum / Nd) * (y[i] - ysum / Nd);
  auto cross = [N](const Mat& A, const Mat& B) {
    Mat C(A[0].size(), std::vector<double>(B[0].size(), 0.0));
    for (size_t i = 0; i < N; ++i)
      for (size_t a = 0; a < A[0].size(); ++a)
        for (size_t c = 0; c < B[0].size(); ++c) C[a][c] += A[i][a] * B[i][c];
    return C;
  };
  auto mul = [](const Mat& A, const Mat& B) {
    Mat C(A.size(), std::vector<double>(B[0].size(), 0.0));
    for (size_t i = 0; i < A.size(); ++i)
      for (size_t k = 0; k < B.size(); ++k)
        for (size_t j = 0; j < B[0].size(); ++j) C[i][j] += A[i][k] * B[k][j];
    return C;
  };
  auto tr = [](const Mat& A) {
    Mat T(A[0].size(), std::vector<double>(A.size()));
    for (size_t i = 0; i < A.size(); ++i)
      for (size_t j = 0; j < A[0].size(); ++j) T[j][i] = A[i][j];
    return T;
  };
  const Mat XX = cross(X, X), ZZ = cross(Z, Z), ZX = cross(Z, X);
  Mat Zu(L, std::vector<double>(1, 0.0)), Zy(L, std::vector<double>(1, 0.0));
  for (size_t i = 0; i < N; ++i)
    for (size_t a = 0; a < L; ++a) {
      Zu[a][0] += Z[i][a] * u[i];
      Zy[a][0] += Z[i][a] * y[i];
    }
  const Mat ZZi = e3::invsym(ZZ);
  const double sigma2 = rss / (Nd - dm);
  Mat S(L, std::vector<double>(L, 0.0)), Wm(L, std::vector<double>(L, 0.0));
  for (size_t a = 0; a < L; ++a)
    for (size_t c = 0; c < L; ++c) Wm[a][c] = ZZi[a][c] * Nd / sigma2;  // inv(sigma2 Z'Z/N)
  if (in.vce == "iid") {
    for (size_t a = 0; a < L; ++a)
      for (size_t c = 0; c < L; ++c) S[a][c] = sigma2 * ZZ[a][c] / Nd;
  } else if (in.vce == "hc1") {
    for (size_t i = 0; i < N; ++i)
      for (size_t a = 0; a < L; ++a)
        for (size_t c = 0; c < L; ++c) S[a][c] += u[i] * u[i] * Z[i][a] * Z[i][c];
    for (auto& r : S)
      for (auto& v : r) v /= Nd - dm;
  } else {
    std::map<double, std::vector<double>> g;
    for (size_t i = 0; i < N; ++i) {
      auto& s = g[cc[(*rows)[i]]];
      s.resize(L, 0.0);
      for (size_t a = 0; a < L; ++a) s[a] += Z[i][a] * u[i];
    }
    for (const auto& [k, s] : g)
      for (size_t a = 0; a < L; ++a)
        for (size_t c = 0; c < L; ++c) S[a][c] += s[a] * s[c];
    for (auto& r : S)
      for (auto& v : r) v /= Nd;
  }
  // j: Sargan (iid) or Hansen's J at the two-step efficient GMM fit
  double j = std::nan("");
  if (in.vce == "iid") {
    const Mat q = mul(tr(Zu), mul(ZZi, Zu));
    j = q[0][0] / sigma2;
  } else {
    const Mat Si = e3::invsym(S);
    const Mat XZSi = mul(tr(ZX), Si);
    const Mat A = e3::invsym(mul(XZSi, ZX));
    const Mat b2 = mul(A, mul(XZSi, Zy));
    Mat g(L, std::vector<double>(1, 0.0));
    for (size_t i = 0; i < N; ++i) {
      double xb = 0;
      for (size_t c = 0; c < K; ++c) xb += X[i][c] * b2[c][0];
      for (size_t a = 0; a < L; ++a) g[a][0] += Z[i][a] * (y[i] - xb);
    }
    j = mul(tr(g), mul(Si, g))[0][0] / Nd;
  }
  // canonical correlations: endog and excluded instruments, the included ones partialled out
  const size_t K1 = in.endog.size(), L1 = in.exexog.size(), P = in.exog.size() + (in.cons ? 1 : 0);
  std::vector<double> ccev;
  if (K1 > 0 && L1 >= K1) {
    Mat X1(N, std::vector<double>(K1)), Z1(N, std::vector<double>(L1)), X2(N, std::vector<double>(P, 1.0));
    for (size_t i = 0; i < N; ++i) {
      for (size_t a = 0; a < K1; ++a) X1[i][a] = X[i][a];
      for (size_t a = 0; a < L1; ++a) Z1[i][a] = Z[i][a];
      for (size_t a = 0; a < in.exog.size(); ++a) X2[i][a] = Z[i][L1 + a];
    }
    if (P > 0) {
      const Mat X2i = e3::invsym(cross(X2, X2));
      auto partial = [&](Mat& A) {
        const Mat coef = mul(X2i, cross(X2, A));
        for (size_t i = 0; i < N; ++i)
          for (size_t a = 0; a < A[0].size(); ++a) {
            double s = 0;
            for (size_t k = 0; k < P; ++k) s += X2[i][k] * coef[k][a];
            A[i][a] -= s;
          }
      };
      partial(X1);
      partial(Z1);
    }
    const Mat Sxx = cross(X1, X1), Szz = cross(Z1, Z1), Sxz = cross(X1, Z1);
    // Sxx = R'R (Cholesky); M = R^-T Sxz Szz^-1 Szx R^-1 is symmetric with the ccev
    Mat R(K1, std::vector<double>(K1, 0.0));
    bool ok = true;
    for (size_t c = 0; c < K1 && ok; ++c) {
      double d = Sxx[c][c];
      for (size_t k = 0; k < c; ++k) d -= R[k][c] * R[k][c];
      if (!(d > 0)) ok = false;
      else R[c][c] = std::sqrt(d);
      for (size_t r2 = c + 1; r2 < K1 && ok; ++r2) {
        double s = Sxx[c][r2];
        for (size_t k = 0; k < c; ++k) s -= R[k][c] * R[k][r2];
        R[c][r2] = s / R[c][c];
      }
    }
    if (ok) {
      Mat Ri(K1, std::vector<double>(K1, 0.0));  // inverse of upper-triangular R
      for (size_t c = 0; c < K1; ++c) {
        Ri[c][c] = 1.0 / R[c][c];
        for (size_t r2 = c; r2-- > 0;) {
          double s = 0;
          for (size_t k = r2 + 1; k <= c; ++k) s += R[r2][k] * Ri[k][c];
          Ri[r2][c] = -s / R[r2][r2];
        }
      }
      const Mat M = mul(tr(Ri), mul(Sxz, mul(e3::invsym(Szz), mul(tr(Sxz), Ri))));
      const int n = static_cast<int>(K1);
      std::vector<double> a(K1 * K1), w, zv;
      for (size_t r2 = 0; r2 < K1; ++r2)
        for (size_t c = 0; c < K1; ++c) a[c * K1 + r2] = 0.5 * (M[r2][c] + M[c][r2]);
      if (piet::lapack::dsyevrVAL(n, std::move(a), 0.0, w, zv) == 0 && w.size() == K1)
        ccev.assign(w.rbegin(), w.rend());
    }
  }
  // the Wald chi2 of the slopes on e(V)
  const size_t nSlopes = K - (in.cons ? 1 : 0);
  double chi2 = std::nan("");
  if (nSlopes > 0) {
    Mat Vs(nSlopes, std::vector<double>(nSlopes));
    Mat bs(nSlopes, std::vector<double>(1));
    for (size_t a = 0; a < nSlopes; ++a) {
      bs[a][0] = b[a];
      for (size_t c = 0; c < nSlopes; ++c) Vs[a][c] = eV->data[a][c];
    }
    chi2 = mul(tr(bs), mul(e3::invsym(Vs), bs))[0][0];
  }
  double nClust = std::nan("");
  if (in.vce == "cluster") {
    std::set<double> gs;
    for (const int64_t r : *rows) gs.insert(cc[r]);
    nClust = static_cast<double>(gs.size());
  }
  const double cons = in.cons ? 1.0 : 0.0;
  const double Fdf1 = Kd - cons;
  const double dfR = in.vce == "cluster" ? nClust - 1.0 : Nd - Kd - dm - sdm;
  double F = std::nan("");
  if (Fdf1 > 0 && std::isfinite(chi2)) {
    if (in.small) F = chi2 / Fdf1;
    else if (in.vce == "cluster") F = chi2 / Fdf1 * (nClust - 1.0) / nClust * (Nd - Kd - sdm) / (Nd - 1.0);
    else F = chi2 / Fdf1 * dfR / (Nd - dm);
  }
  auto num = [](double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return std::string(buf);
  };
  auto tail = [&session, &num](const std::string& fn, std::vector<double> args) {
    std::string e = fn + "(";
    for (size_t i = 0; i < args.size(); ++i) e += (i ? "," : "") + num(args[i]);
    const auto v = evalScalarExpr(e + ")", session);
    return v.has_value() ? *v : std::nan("");
  };
  auto put = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  auto putS = [&session](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  auto putM = [&session](const std::string& nm, eval::EvalMatrix m) {
    for (auto& kv : session.eval.eMatrices)
      if (kv.first == nm) {
        kv.second = std::move(m);
        session.noteEOnFit(nm);
        return;
      }
    session.eval.eMatrices.emplace_back(nm, std::move(m));
    session.noteEOnFit(nm);
  };
  const double r2c = 1.0 - rss / yyc, r2u = 1.0 - rss / yy;
  const double r2 = in.cons ? r2c : r2u;
  put("inexog_ct", static_cast<double>(in.exog.size()));
  put("exexog_ct", static_cast<double>(L1));
  put("endog_ct", static_cast<double>(K1));
  put("partial_ct", sdm);
  if (in.ivar.empty()) put("df_m", Fdf1);  // xtivreg2 posts its own df_m
  put("sdofminus", sdm);
  put("dofminus", dm);
  put("center", 0.0);
  put("r2", r2);
  put("rss", rss);
  put("mss", (in.cons ? yyc : yy) - rss);
  put("r2_a", 1.0 - (1.0 - r2) * (in.cons ? Nd - 1.0 : Nd) / (Nd - Kd - dm - sdm));
  put("F", F);
  put("Fp", std::isfinite(F) ? tail("Ftail", {Fdf1, dfR, F}) : std::nan(""));
  put("Fdf1", Fdf1);
  put("Fdf2", dfR);
  put("yy", yy);
  put("yyc", yyc);
  put("cons", cons);
  put("partialcons", sdm);
  put("nocollin", 0.0);
  if (in.small) put("df_r", dfR);
  const double jdf = Ld - Kd;
  put("j", jdf == 0 ? 0.0 : j);
  put("jdf", jdf);
  if (jdf > 0) put("jp", chi2UpperTailIntegerDf(jdf, j));
  if (in.vce == "iid") {
    put("sargan", jdf == 0 ? 0.0 : j);
    put("sargandf", jdf);
    if (jdf > 0) put("sarganp", chi2UpperTailIntegerDf(jdf, j));
  }
  put("ll", -0.5 * Nd * (1.0 + std::log(2.0 * M_PI) + std::log(rss / Nd)));
  put("rankV", Kd);
  put("rankS", Ld);
  put("rankxx", Kd);
  put("rankzz", Ld);
  put("condxx", symCond(XX));
  put("condzz", symCond(ZZ));
  put("r2c", r2c);
  put("r2u", r2u);
  if (!ccev.empty()) {
    eval::EvalMatrix ce, cd;
    ce.rownames = cd.rownames = {"r1"};
    std::vector<double> cev, cdv;
    for (size_t a = 0; a < ccev.size(); ++a) {
      ce.colnames.push_back("c" + std::to_string(a + 1));
      cev.push_back(ccev[a]);
      cdv.push_back(ccev[a] / (1.0 - ccev[a]));
    }
    cd.colnames = ce.colnames;
    ce.data.push_back(cev);
    cd.data.push_back(cdv);
    put("cd", cdv.back());
    putM("ccev", std::move(ce));
    putM("cdev", std::move(cd));
    // xtivreg2: ivreg2 posts the Cragg-Donald F on N - L - dofminus (the engine's
    // first-stage F does not carry dofminus)
    if (!in.ivar.empty() || in.hdfeTags) {
      const double cdf = cdv.back() * (Nd - sdm - Ld - dm) / static_cast<double>(L1);
      put("cdf", cdf);
      if (in.vce == "iid") put("widstat", cdf);
    }
    // xtivreg2 robust/cluster: ivreg2's idstat = chi2/N (N-dofminus) (robust) or chi2
    // (cluster); rkf from the engine's Wald F, whose cluster form divides by N-L-1 where
    // ivreg2's has N-L (bank e6d8d96f robust: idstat 3.7000425 = 4.3167162 x 288/336,
    // rkf 1.8990335; 49fc43aa cluster: idstat 1.8205421, rkf .85977685 = .85719494 x
    // 333/332)
    // ivreghdfe: the engine's KP statistics are ivreghdfe's as they stand (bank 9e7223da
    // robust: idstat 2.3373244, rkf 1.5037092; 23841851 cluster: 1.3951206, 10.521661)
    if ((!in.ivar.empty() || in.hdfeTags) && in.vce != "iid" && K1 == 1 &&
        std::isfinite(in.kpLm) && std::isfinite(in.kpWaldF)) {
      const bool xt = !in.ivar.empty();
      const double idstat = xt && in.vce == "hc1" ? in.kpLm * (Nd - dm) / Nd : in.kpLm;
      const double rkf =
          !xt || in.vce == "hc1" ? in.kpWaldF : in.kpWaldF * (Nd - Ld) / (Nd - Ld - 1.0);
      const double iddf = Ld - Kd + 1.0;
      put("idstat", idstat);
      put("iddf", iddf);
      put("idp", chi2UpperTailIntegerDf(iddf, idstat));
      put("rkf", rkf);
      put("widstat", rkf);
    }
    if (in.vce == "iid") {
      const double idstat = (Nd - dm) * ccev.back();
      const double iddf = Ld - Kd + 1.0;
      put("idstat", idstat);
      put("iddf", iddf);
      put("idp", chi2UpperTailIntegerDf(iddf, idstat));
    }
  }
  std::vector<std::string> zRow = zNames;
  if (in.cons) zRow.push_back("_cons");
  eval::EvalMatrix sm, wm;
  sm.rownames = sm.colnames = wm.rownames = wm.colnames = zRow;
  sm.data = S;
  wm.data = Wm;
  putM("S", std::move(sm));
  putM("W", std::move(wm));
  auto join = [](const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
    return s;
  };
  const std::string insts = join(zNames);
  for (const std::string sfx : {"", "0", "1"}) {
    if (!sfx.empty()) putS("depvar" + sfx, in.depvar);
    putS("instd" + sfx, join(in.endog));
    putS("insts" + sfx, insts);
    putS("exexog" + sfx, join(in.exexog));
    putS("inexog" + sfx, join(in.exog));
  }
  if (!in.exexogDropped.empty()) {
    // the typed list (unsuffixed), the typed list with o. on the dropped (0), the kept (1)
    std::vector<std::string> marked;
    for (const auto& z : in.exexogTyped)
      marked.push_back(std::find(in.exexogDropped.begin(), in.exexogDropped.end(), z) !=
                               in.exexogDropped.end()
                           ? "o." + z
                           : z);
    putS("exexog", join(in.exexogTyped));
    putS("exexog0", join(marked));
    putS("insts", join(in.exexogTyped) + (in.exog.empty() ? "" : " " + join(in.exog)));
    putS("insts0", join(marked) + (in.exog.empty() ? "" : " " + join(in.exog)));
    putS("collin", join(in.exexogDropped));
  }
  putS("ivreg2cmd", in.ivreg2cmd);
  // reghdfe's absorption bookkeeping (bank 906be622 `absorb(rep78)`, ab2d02d8
  // `absorb(rep78 foreign)`, cb6c948f `absorb(rep78) cl(rep78)`)
  if (!in.fe.empty()) postIvreghdfeAbsorbed(session, in.fe, in.dofTable);
  putS("version", in.version);
  putS("predict", in.predict);

  putS("title", "IV (2SLS) estimation");
  putS("ranktestcmd", "ranktest");
  putS("partialsmall", "small");
  putS("marginsok", "XB default");
  putS("marginsnotok", "Residuals SCores");
  putS("properties", "b V");
  putS("hacsubtitleB", "Estimates efficient for homoskedasticity only");
  putS("hacsubtitleV",
       in.vce == "iid" ? "Statistics consistent for homoskedasticity only"
                       : (in.vce == "hc1" ? "Statistics robust to heteroskedasticity"
                                          : "Statistics robust to heteroskedasticity and clustering on " +
                                                in.clusterVar));
  // first/ffirst/savefirst: the Anderson-Rubin and Stock-Wright tests of the excluded
  // instruments in the reduced form of y (iid only; bank f130998d `ivreg2 ..., savefirst`:
  // arf 6.4911704, archi2 13.724189, sstat 11.57708): with the included instruments
  // partialled out, q = y~'P(Z1~) y~; arf = (q/L1) / (rss_rf/(N-L)), archi2 = q/(rss_rf/N),
  // sstat = N q / y~'y~; dfs L1 and N-L (N less dofminus under xtivreg2: bank f34c2bf0).
  if (in.firstStats && in.vce == "iid" && L1 > 0) {
    Mat Z1(N, std::vector<double>(L1)), X2(N, std::vector<double>(P, 1.0)), yt(N, std::vector<double>(1));
    for (size_t i = 0; i < N; ++i) {
      for (size_t a = 0; a < L1; ++a) Z1[i][a] = Z[i][a];
      for (size_t a = 0; a < in.exog.size(); ++a) X2[i][a] = Z[i][L1 + a];
      yt[i][0] = y[i];
    }
    if (P > 0) {
      const Mat X2i = e3::invsym(cross(X2, X2));
      for (Mat* A : {&Z1, &yt}) {
        const Mat coef = mul(X2i, cross(X2, *A));
        for (size_t i = 0; i < N; ++i)
          for (size_t a = 0; a < (*A)[0].size(); ++a) {
            double s2 = 0;
            for (size_t k = 0; k < P; ++k) s2 += X2[i][k] * coef[k][a];
            (*A)[i][a] -= s2;
          }
      }
    }
    const Mat zy = cross(Z1, yt);
    const double q = mul(tr(zy), mul(e3::invsym(cross(Z1, Z1)), zy))[0][0];
    const double yty = cross(yt, yt)[0][0];
    const double rssRf = yty - q;
    const double ardf = static_cast<double>(L1), ardfR = Nd - Ld - dm - sdm;
    const double arf = (q / ardf) / (rssRf / ardfR), archi2 = q / (rssRf / (Nd - dm)),
                 sstat = (Nd - dm) * q / yty;
    put("arf", arf);
    put("arfp", tail("Ftail", {ardf, ardfR, arf}));
    put("archi2", archi2);
    put("archi2p", chi2UpperTailIntegerDf(ardf, archi2));
    put("ardf", ardf);
    put("ardf_r", ardfR);
    put("sstat", sstat);
    put("sstatdf", ardf);
    put("sstatp", chi2UpperTailIntegerDf(ardf, sstat));
  }
  if (in.vce == "cluster") putS("vce", "robust cluster");  // ivreg2's spelling (bank eacd5824)
  if (in.small) {
    putS("small", "small");
    putS("_r_z__CL", "t");
  }
  // ivreghdfe with absorb() is a small-sample fit referenced on t(df_r): the block carries
  // the df its table uses, so r(table) is posted on it (bank 906be622: r(table) df 62)
  if (in.small && !in.fe.empty() && block != nullptr && block->is_object()) {
    (*block)["df_r"] = dfR;
    if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object())
      (*session.lastEstBlock)["df_r"] = dfR;
  }
  if (!in.ivar.empty() || in.hdfeTags) putS("model", K1 > 0 ? "iv" : "ols");
  // r(): ivreg2's last `_ms_parse_parts`, the last excluded instrument (posted on top
  // of the fit's r() by the r-class lifecycle, block key r_after_fit)
  if (!in.exexog.empty() && block != nullptr && block->is_object()) {
    ojson ra;
    ra["scalars"] = {{"omit", 0.0}, {"k_fac", 0.0}, {"k_var", 1.0}, {"k_Lvar", 0.0}, {"k_func", 0.0}};
    ra["macros"] = {{"name", in.exexog.back()}, {"type", "variable"}};
    // ivreghdfe ends on its coefficient table's settings (bank 1cc14749: r(mcmethod))
    if (in.hdfeTags) {
      ra["scalars"] = ojson::object();
      ra["macros"] = {{"mcmethod", "noadjust"}};
    }
    // `first` stores the first stages as _ivreg2_<endog> and its estimates listing
    // leaves their names (bank 674356a1: r(names) _ivreg2_mpg)
    if (in.first) {
      std::string names;
      const std::string pre = in.ivar.empty() ? "_ivreg2_" : "_xtivreg2_";  // bank 8a466213
      for (const auto& e : in.endog) names += (names.empty() ? "" : " ") + (pre + e);
      ra["macros"]["names"] = names;
    }
    (*block)["r_after_fit"] = ra;
    if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object())
      (*session.lastEstBlock)["r_after_fit"] = ra;
  }
  return true;
}

// ivregress's specification errors (Stata's ivregress_check2collin for 2sls,
// ivregress_checkcollin for liml and gmm; the same five checks in the same order), on
// the lists as Stata expands them: a plain name or abbreviation or wildcard expanded
// against the data, an operator token compared as typed. Every one is r(498).
// `perfect` drops the endogenous-in-instruments check.
std::optional<ojson> ivregressSpecRefusalM4b(const IvParenResult& iv, bool perfect,
                                             SessionState& session) {
  auto expand = [&session](const std::vector<std::string>& toks) {
    std::vector<std::string> out;
    for (const auto& t : toks) {
      if (t.find_first_of(".#()") == std::string::npos) {
        loops::VarlistExpandResult ex = loops::expandVarlist(t, session);
        if (!ex.isError && !loops::checkKnownVarlist(ex.tokens, session).has_value()) {
          out.insert(out.end(), ex.tokens.begin(), ex.tokens.end());
          continue;
        }
      }
      out.push_back(t);
    }
    return out;
  };
  const std::vector<std::string> endog = expand(iv.endog), exog = expand(iv.exog),
                                 inst = expand(iv.instruments), dep = expand({iv.y});
  auto common = [](const std::vector<std::string>& a, const std::vector<std::string>& b) {
    std::vector<std::string> out;
    for (const auto& x : a)
      if (std::find(b.begin(), b.end(), x) != b.end() &&
          std::find(out.begin(), out.end(), x) == out.end())
        out.push_back(x);
    return out;
  };
  if (const auto both = common(exog, endog); !both.empty())
    return stataRefusalM4b(both.front() + " included in both exogenous and endogenous variable lists",
                           498);
  if (!perfect)
    if (const auto both = common(endog, inst); !both.empty())
      return stataRefusalM4b(
          both.front() + " included in both endogenous and excluded exogenous variable lists", 498);
  if (const auto both = common(dep, endog); !both.empty())
    return stataRefusalM4b(joinSpaceM4(both) + " specified as both regressand and endogenous regressor",
                           498);
  if (const auto both = common(dep, exog); !both.empty())
    return stataRefusalM4b(joinSpaceM4(both) + " specified as both regressand and exogenous regressor",
                           498);
  if (const auto both = common(dep, inst); !both.empty())
    return stataRefusalM4b(
        joinSpaceM4(both) + " specified as both regressand and excluded exogenous variable", 498);
  return std::nullopt;
}

// Whether `typed` is one of the options ivreghdfe's estimation syntax names (ivreg2's
// list plus absorb() and residuals()), by Stata's abbreviation rule: a prefix of the
// name at least as long as its capitalised part. Read from the installed
// ivreghdfe 4.1.11's syntax statement (the table lives in ivreghdfe_absorb.cpp).
bool ivreghdfeSyntaxOptionM4(const std::string& typed) { return ivreghdfeOwnSyntaxOption(typed); }
}  // namespace

// `reportOut` (BUG-1227): ivregress's `first` report -- "First-stage regressions" and
// each stage's header and table (ivregressFirstHeaderM4b) -- as a display block the
// caller pushes ahead of the estimation block, where Stata prints it. The dispatcher's
// ivregress arm passes it (declared there: piet/handlers.h keeps the seven-argument
// form, which keeps every first stage in the block's warnings, as before).
ojson runIvRegress(const std::string& method, const eval::ParsedCommand& parsed, bool allowAbsorb,
                    const std::string& stataCmd, SessionState& session, bool smallDefault,
                    bool forceSmall, ojson* reportOut) {
  if (!session.currentHbin().has_value()) return eval::noDataLoaded();
  // ivregress vce(bootstrap[, opts]): the bootstrap prefix runs the fit
  // (estimation/ivregress_resampling.cpp).
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress")
    if (auto bs = ivregressVceBootstrapM4b(parsed, session)) return *bs;

  IvParenResult iv = parseIvParenM4(parsed.varlist, /*exogAfterParen=*/true);
  // ivregress 2sls with no (endog = instruments) block fits the regressors as their own
  // instruments: OLS with ivregress's large-sample statistics (bank 445c8b8e `ivregress
  // 2sls price weight mpg`: weight 1.746559 se .6282189, chi2(2) 30.73, footnote "(no
  // endogenous regressors)").
  bool exogOnly = false;
  if (iv.errored && stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" &&
      method == "2sls" && !parsed.varlist.empty()) {
    bool paren = false;
    for (const auto& t : parsed.varlist) paren = paren || t.find_first_of("()=") != std::string::npos;
    if (!paren) {
      iv = IvParenResult{};
      iv.y = parsed.varlist[0];
      iv.exog.assign(parsed.varlist.begin() + 1, parsed.varlist.end());
      exogOnly = true;
    }
  }
  if (iv.errored) {
    return engineErrorBlockM4("syntax_error: `" + stataCmd + "` " + iv.errorMsg, "syntax_error");
  }
  // FU-475: the engine applies --keepif after its time-series operators only
  // for a restriction it can evaluate on the full frame.
  if (auto refused = tsFitRestrictionRefusal(parsed, stataCmd)) return *refused;

  bool isLiml = (method == "liml");
  std::string cobraCmd = isLiml ? "liml" : "iv";

  // `first` (w2b_estim.log:879 ivregress_first, :1064 ivreghdfe_first):
  // each first stage is displayed, the fit itself is unchanged (both arms'
  // _b/_se are the option-free fits' -- :919 against ivreg2_ctl :1060, :1185
  // against ivreghdfe_ctl :1301). The stages come from the
  // engine's `--savefirst` estimate: `regress ENDOG EXCLUDED_IVS EXOG` under the
  // parent's vce, small-sample statistics always (cmd_iv's usage text; the
  // FE-absorbed stage reproduces :1078-1079, z1 .2657743 / .1072108). gmm and
  // liml are refused: their first-stage tables are not measured, and liml's
  // engine command has no --savefirst at all.
  bool wantFirst = false;
  // ivreg2's partial(varlist) (w2b_estim.log:969-1013 ivreg2_partial):
  // Frisch-Waugh-Lovell -- see dropCoefsM4b. ivreg2/xtivreg2 only: ivregress and
  // ivreghdfe keep refusing the key through the net below.
  const bool partialAllowed = (stataCmd == "ivreg2" || stataCmd == "xtivreg2");
  bool wantPartial = false;
  std::vector<std::string> partialVars;
  // ivregress's `small` (t/F small-sample statistics; w2s_multiway_class.log
  // :875/:880 mw_iv_c2s `vce(cluster id id2) small`: e(small) `small`, df_r 6).
  bool wantSmallOpt = false;
  std::optional<double> ivLevel;  // ivregress level(#)
  for (const auto& [k, v] : parsed.opts) {
    if (k == "small" && stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
      if (!v.isBool) return stataRefusalM4b("option small() not allowed", 198);
      wantSmallOpt = true;
    }
  }
  if (wantSmallOpt) forceSmall = true;
  // ivreghdfe's `small`: ivreg2's small-sample statistics. absorb() already implies it
  // (bank 2b4faafa `absorb(rep78) small` stores what 906be622 `absorb(rep78)` does);
  // without absorb() it turns ivreg2's large-sample default into the t/F fit.
  const bool hdfeTypedOpt = stataCmd == "ivreghdfe" && lowerM4(parsed.cmd) == "ivreghdfe";
  bool hdfeSmallOpt = false;
  if (hdfeTypedOpt) {
    for (const auto& [k, v] : parsed.opts) {
      if (k != "small") continue;
      if (!v.isBool) return stataRefusalM4b("option small() not allowed", 198);
      hdfeSmallOpt = true;
    }
  }
  if (hdfeSmallOpt) forceSmall = true;
  // ivreghdfe's residuals(name) / residuals2 (saved only under absorb(), below)
  IvreghdfeResidRequest hdfeResid;
  if (hdfeTypedOpt)
    if (auto bad = parseIvreghdfeResidOption(parsed.opts, hdfeResid)) return *bad;
  for (const auto& [k, v] : parsed.opts) {
    if (k == "first") {
      if (!v.isBool) return stataRefusalM4b("option first() not allowed", 198);
      wantFirst = true;
    } else if (k == "partial" && partialAllowed) {
      if (v.isBool || splitTokensM4(v.strValue).empty()) {
        return stataRefusalM4b("option partial() requires a varlist", 198);
      }
      wantPartial = true;
      for (const auto& t : splitTokensM4(v.strValue)) partialVars.push_back(t);
    }
  }
  // ivreg2's ffirst / savefirst / savefprefix(P) (ivreg2 runs the first-stage
  // block for any of first/ffirst/savefirst; savefprefix implies savefirst).
  // ffirst prints the summary statistics only; savefirst stores each first stage as
  // `estimates store <prefix><endog>` (default prefix _ivreg2_); both post
  // e(first) (:2071-2073). w2d_uncovered.log:1506 ivreg2_ffirst_savefirst_068,
  // :1623 ivreg2_cluster_ffirst_057. xtivreg2 passes first/ffirst/savefprefix() on to
  // ivreg2 (xtivreg2): its default prefix is `_xtivreg2_`, and a
  // bare `first` saves the stages only to drop them again, so it
  // posts e(first) without stored estimates or e(firsteqs).
  const bool ivreg2Typed = stataCmd == "ivreg2" && lowerM4(parsed.cmd) == "ivreg2";
  const bool xtivreg2Typed = stataCmd == "xtivreg2" && lowerM4(parsed.cmd) == "xtivreg2";
  const bool ivreg2Family = ivreg2Typed || xtivreg2Typed;
  // ivreg2's and ivreghdfe's legacy `gmm` option (the full word; `gmm2` is gmm2s):
  // refused r(198) with the translation table they print (bank 7ef1c059 `ivreg2 ...,
  // gmm`, 418e7967 `ivreghdfe ..., absorb(rep78) gmm`). xtivreg2 runs it (bank 9927b253).
  if (ivreg2Typed || (stataCmd == "ivreghdfe" && lowerM4(parsed.cmd) == "ivreghdfe")) {
    for (const auto& kv : parsed.opts)
      if (lowerM4(kv.first) == "gmm")
        return stataRefusalM4b(
            "-gmm- is no longer a supported option; use -gmm2s- with the appropriate option\n"
            "      gmm             =  gmm2s robust\n"
            "      gmm robust      =  gmm2s robust\n"
            "      gmm bw()        =  gmm2s bw()\n"
            "      gmm robust bw() =  gmm2s robust bw()\n"
            "      gmm cluster()   =  gmm2s cluster()",
            198);
  }
  bool wantFfirst = false, wantSavefirst = false;
  std::string savefprefix;
  if (ivreg2Family) {
    for (const auto& [k, v] : parsed.opts) {
      if (k == "ffirst" || k == "savefirst") {
        if (!v.isBool) return stataRefusalM4b("option " + k + "() not allowed", 198);
        (k == "ffirst" ? wantFfirst : wantSavefirst) = true;
      } else if (k == "savefprefix") {
        const std::string pre = v.isBool ? std::string() : trimM4(v.strValue);
        if (pre.empty() || pre.find_first_of(" \t") != std::string::npos)
          return stataRefusalM4b("option savefprefix() incorrectly specified", 198);
        savefprefix = pre;
        wantSavefirst = true;
      }
    }
    if (xtivreg2Typed && wantSavefirst && savefprefix.empty()) savefprefix = "_xtivreg2_";
  }
  if (wantFirst && method != "2sls") {
    return engineErrorBlockM4(
        "Option `first` is a valid Stata option that this version of PIET implements for the "
        "2SLS estimator only (`" + stataCmd + "` with " + method + " has no measured "
        "first-stage table).",
        "unsupported_option");
  }
  if (wantPartial) {
    // The partialled-out variables must be included exogenous regressors typed
    // as plain names (`_cons` alone partials the constant only). A factor or
    // operator token has no single coefficient to drop, so it is refused rather
    // than guessed at.
    for (const auto& pv : partialVars) {
      if (pv == "_cons") continue;
      if (pv.find_first_of(".#()") != std::string::npos) {
        return engineErrorBlockM4(
            "partial(" + pv + "): this version of PIET partials out plain exogenous "
            "variables only (no factor-variable or time-series operators).",
            "unsupported_option");
      }
      if (std::find(iv.exog.begin(), iv.exog.end(), pv) == iv.exog.end()) {
        return stataRefusalM4b("partial(): " + pv + " is not an included exogenous regressor",
                               198);
      }
    }
    if (method != "2sls") {
      // Efficient two-step GMM re-weights with the partialled-out regressors in
      // the moment conditions; FWL invariance is not measured there.
      return engineErrorBlockM4(
          "Option `partial()` is a valid Stata option that this version of PIET implements for "
          "the 2SLS estimator only.",
          "unsupported_option");
    }
  }

  std::vector<std::string> argv = {cobraCmd, "--y", iv.y};
  if (exogOnly) {
    argv.push_back("--exog-only");
  } else {
    argv.insert(argv.end(), {"--endog", joinCommaM4(iv.endog), "--instruments",
                             joinCommaM4(iv.instruments)});
  }
  // cobra iv/liml both REJECT an explicit `--x "(intercept)"` placeholder
  // (live-verified: "column not found: (intercept)") — unlike feols/xtreg,
  // which REQUIRE that literal when there are no exogenous controls. Only
  // push --x when there is a genuine exogenous-controls list.
  if (!iv.exog.empty()) {
    argv.push_back("--x");
    argv.push_back(joinCommaM4(iv.exog));
  }
  // ivreghdfe's cluster() with three or more variables (StataBE 19.5, BUG-1189;
  // scratch-laneA/agents/p-est-a/k3.do): ivreghdfe clusters on the first two only
  // (ivreghdfe `tokenize `cluster''), drops the rows missing any listed
  // variable (markout) and posts e(clustvar) with every one. cluster(id id2
  // id3) is the cluster(id id2) fit -- N 180, N_clust 7 (30 and 7), _se[x1]
  // .15468183635897548, e(vce) "robust two-way cluster", e(clustvar) "id id2 id3" --
  // and with id3 missing in 12 rows it is that fit `if !missing(id3)` (N 168). `pv` is
  // the parse the VCE reader sees: the list cut to its first two names.
  eval::ParsedCommand pv = parsed;
  // ivregress 2sls/liml: vce(unadjusted) (abbreviated to `un`..) is the default
  // conventional VCE (bank 01ad996841 `ivregress 2sls ..., vce(unadjusted)`: the default
  // fit's e(V), e(vce) unadjusted).
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" &&
      (method == "2sls" || method == "liml")) {
    pv.opts.erase(std::remove_if(pv.opts.begin(), pv.opts.end(),
                                 [](const auto& kv) {
                                   if (kv.first != "vce" || kv.second.isBool) return false;
                                   const std::string t = lowerM4(trimM4(kv.second.strValue));
                                   return t.size() >= 2 && std::string("unadjusted").rfind(t, 0) == 0;
                                 }),
                  pv.opts.end());
  }
  std::vector<std::string> extraClusterVars;
  std::string allClusterVars;
  if (stataCmd == "ivreghdfe" && lowerM4(parsed.cmd) == "ivreghdfe") {
    for (auto& [k, v] : pv.opts) {
      if (v.isBool) continue;
      std::vector<std::string> toks;
      std::string head;
      if (k == "cluster") {
        toks = splitTokensM4(v.strValue);
      } else if (k == "vce" || k == "vcov") {
        std::string rest;
        if (canonicalVceType(v.strValue, &rest) == "cluster") {
          toks = splitTokensM4(rest);
          head = "cluster ";
        }
      }
      if (toks.size() < 3) continue;
      allClusterVars = joinSpaceM4(toks);
      extraClusterVars.assign(toks.begin() + 2, toks.end());
      v.strValue = head + toks[0] + " " + toks[1];
    }
  }
  std::optional<std::string> keepif = parsed.ifExpr;
  // ivreghdfe's `in a/b`: an observation-number condition joined to the `if` (bank
  // 7848b43c `ivreghdfe ... in 1/60, absorb(rep78)`); its registry row is the only IV
  // row that lets the range through.
  if (hdfeTypedOpt && parsed.inRange.has_value() && !parsed.inRange->empty()) {
    if (auto err = est_detail::inRangeConditionM4(session, parsed, keepif, stataCmd)) return *err;
  }
  if (!extraClusterVars.empty()) {
    std::string present;
    for (const auto& c : extraClusterVars)
      present += (present.empty() ? "" : " & ") + std::string("!missing(") + c + ")";
    keepif = keepif.has_value() ? "(" + *keepif + ") & " + present : present;
  }
  // `in #/#` (ivregress, ivreg): the observation-number range of the data in memory,
  // ANDed with `if` (bank e21c8be4 `ivregress 2sls ... in 1/60`: N 60; b04b6294 `if
  // price>3500 in 1/70`). The engine reads `_n` over the full frame it is handed.
  if (parsed.inRange.has_value() && !trimM4(*parsed.inRange).empty()) {
    int64_t nRows = 0;
    try {
      if (Datastore* ds = session.datastore()) nRows = ds->nRows();
    } catch (const std::exception&) {
      nRows = 0;
    }
    const InRangeBounds bd = parseInRangeBounds(*parsed.inRange, nRows);
    if (!bd.ok)
      return stataRefusalM4b(bd.refusal.empty() ? std::string("invalid syntax") : bd.refusal, 198);
    const std::string rowCond =
        "(_n>=" + std::to_string(bd.a) + " & _n<=" + std::to_string(bd.b) + ")";
    keepif = keepif.has_value() ? "(" + *keepif + ") & " + rowCond : rowCond;
  }
  if (keepif.has_value()) {
    argv.push_back("--keepif");
    argv.push_back(*keepif);
  }

  // --fe via absorb() — ivreghdfe / the reghdfe-paren form ONLY. Real
  // Stata's `ivregress` has no absorb() option of its own at all.
  std::string feRaw;
  bool sawAbsorb = false;
  for (const auto& [k, v] : parsed.opts) {
    if (k == "absorb") {
      sawAbsorb = true;
      if (!v.isBool) feRaw = v.strValue;
    }
  }
  // ivreghdfe's small-sample statistics come with absorb() (the absorbed effects are
  // partialled out, e(partialsmall) small); without absorb() it is ivreg2's
  // large-sample fit (bank 1cc14749 `ivreghdfe price weight (mpg = length turn)`:
  // e(V)[1,1] 1229064.56 = the small-sample 1280996.87 x 71/74, e(rmse) sqrt(RSS/N);
  // 114b5857 `..., nocons` alike).
  if (stataCmd == "ivreghdfe" && !sawAbsorb) smallDefault = false;
  // ivregress 2sls's `dfabsorb` (abbreviation dfabs): the absorbed dof net of the levels
  // the absorbed variables share; it needs absorb(), r(198) (ivregress_2sls).
  bool ivDfabsorb = false;
  IvAbsorbSpecM4b ivAbsorb;  // ivregress's own absorb(): terms and settings
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
    for (const auto& [k0, v] : parsed.opts) {
      const std::string k = lowerM4(k0);
      if (v.isBool && k.size() >= 5 && std::string("dfabsorb").rfind(k, 0) == 0) ivDfabsorb = true;
    }
    if (ivDfabsorb && !sawAbsorb)
      return stataRefusalM4b("option dfabsorb requires option absorb(varlist)", 198);
  }
  if (sawAbsorb) {
    if (!allowAbsorb) {
      // ivreg passes absorb() on to _regress, which refuses it r(101) (bank 49ba4131
      // `ivreg price weight (mpg = length turn), absorb(rep78)`).
      if (lowerM4(parsed.cmd) == "ivreg") return stataRefusalM4b("option absorb() not allowed", 101);
      return engineErrorBlockM4("option `absorb` not allowed", "unsupported_option");
    }
    // absorb() is ivregress 2sls's alone: the liml and gmm estimators take no such
    // option and refuse it as any unknown option, r(198) (ivregress_liml / _gmm).
    if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && method != "2sls")
      return stataRefusalM4b("option absorb() not allowed", 198);
    // What 2sls's absorb() may not be combined with (ivregress_2sls, in its order):
    // noconstant or hascons r(184); multiway clustering r(184); vce(hac kernel) r(184),
    // after the hac rule that admits only aweights (r(498)).
    if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
      for (const auto& [k0, v] : parsed.opts) {
        const std::string k = lowerM4(k0);
        if (v.isBool && k.size() >= 3 && std::string("noconstant").rfind(k, 0) == 0)
          return stataRefusalM4b("options noconstant and absorb() may not be combined", 184);
        if (v.isBool && !k.empty() && std::string("hascons").rfind(k, 0) == 0)
          return stataRefusalM4b("options hascons and absorb() may not be combined", 184);
      }
      for (const auto& [k0, v] : parsed.opts) {
        if (lowerM4(k0).rfind("vce", 0) != 0 || v.isBool) continue;
        const std::vector<std::string> t = splitTokensM4(lowerM4(trimM4(v.strValue)));
        if (t.size() >= 3 && t[0].size() >= 2 && std::string("cluster").rfind(t[0], 0) == 0)
          return stataRefusalM4b("option absorb(varlist) may not be combined with multiway clustering",
                                 184);
      }
      for (const auto& [k0, v] : parsed.opts) {
        if (lowerM4(k0).rfind("vce", 0) != 0 || v.isBool) continue;
        const std::vector<std::string> t = splitTokensM4(lowerM4(trimM4(v.strValue)));
        if (t.empty() || t[0] != "hac") continue;
        if (parsed.weightType.has_value()) {
          const std::string w = lowerM4(*parsed.weightType);
          const std::string full = w == "fw" ? "fweight" : w == "iw" ? "iweight" : w == "pw" ? "pweight"
                                   : w == "aw" ? "aweight" : w;
          if (full != "aweight")
            return stataRefusalM4b(full + "s not allowed with option vce(hac kernel)", 498);
        }
        return stataRefusalM4b("options absorb(varlist) and vce(hac kernel) may not be combined", 184);
      }
    }
    std::vector<std::string> feToks = splitTokensM4(feRaw);
    if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
      if (auto err = parseIvregressAbsorbM4b(feRaw, parsed.opts, session, &ivAbsorb)) return *err;
      feToks = ivAbsorb.terms;
      ivDfabsorb = ivDfabsorb || ivAbsorb.dfabsorb;
    }
    if (!feToks.empty()) {
      argv.push_back("--fe");
      argv.push_back(joinCommaM4(feToks));
      // ivregress's own absorb() (Stata 19): the absorbed variables are projected out
      // with each variable's mean added back, so the fit keeps _cons (bank 0b7a672b
      // `ivregress 2sls price weight (mpg = length turn), absorb(rep78)`: _cons
      // -39495.58, se 23645.6), and no observation is dropped (e(ksingle) counts the
      // single-row levels).
      if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
        argv.push_back("--fe-meanshift");
        argv.push_back("--keep-singletons");
        // One absorbed variable has nothing to share: the option is ignored there
        // (counted as typed, as e(adjdf) is).
        if (ivDfabsorb && std::max(feToks.size(), ivAbsorb.parsedTerms) > 1)
          argv.push_back("--fe-dfabsorb");
      }
    }
  }

  // vce()/robust/legacy cluster(). cobra `iv` supports iid/hc1/cluster/
  // twoway (BS-067's splitClusterVarsM4 reused unchanged). cobra `liml` has
  // NO working vcov surface at all — live-verified: `--vcov hc1` is
  // silently ACCEPTED (exit 0, no error) but produces the IDENTICAL
  // classical/asymptotic SE either way, i.e. a true engine no-op rather
  // than a rejection. Forwarding a user's vce()/robust/cluster() to liml
  // would silently claim a robust/clustered SE the engine never actually
  // computed — an honest reject before ever building the argv, matching
  // this batch's "never forward a flag the engine demonstrably ignores"
  // rule (see also noconstant/level below, and the report's cobra_runner.cpp
  // masking-bug finding for the OTHER half of that rule: options the engine
  // hard-errors on but whose stdout gets parsed as a false success anyway).
  // Observation weights: [aw=]/[pw=] reach here for ivreg2, xtivreg2, ivregress and
  // ivreghdfe (their registry rows admit them). ivreg2 treats pweight as
  // aweight plus robust, so a bare pweight fits robust, as regress does (BUG-536's twin).
  std::string ivWtype;
  if (parsed.weightType.has_value() && parsed.weightVar.has_value() && !parsed.weightVar->empty()) {
    const std::string wt = lowerM4(*parsed.weightType);
    if (wt == "aw" || wt == "aweight") ivWtype = "aw";
    else if (wt == "pw" || wt == "pweight") ivWtype = "pw";
    // fweight / iweight: ivregress and ivreg (the engine's frequency model; bank
    // 0390dc6d `ivregress ... [fweight=w]`: N 149, rmse 6307.92, the same numbers under
    // [iweight=w] e9ab4db6). iweights only under the default VCE: Stata refuses them with
    // vce(cluster), and their robust variance is not implemented here.
    else if ((wt == "fw" || wt == "fweight" || wt == "iw" || wt == "iweight") &&
             stataCmd == "ivregress") {
      const bool iw = wt[0] == 'i';
      // iweights take only the unadjusted VCE, r(101) otherwise. The VCE type is
      // vce()'s, robust's or cluster()'s; with none, 2sls and liml are unadjusted and
      // gmm takes wmatrix()'s type, robust when wmatrix() is absent too (ivregress_2sls,
      // _liml, _gmm). 2sls names the type in its message, liml and gmm do not.
      std::string vceType, wmType;
      for (const auto& [k0, v] : parsed.opts) {
        const std::string k = lowerM4(k0);
        const std::string tok =
            v.isBool ? std::string() : lowerM4(splitTokensM4(trimM4(v.strValue)).empty()
                                                   ? std::string()
                                                   : splitTokensM4(trimM4(v.strValue)).front());
        auto covtype = [](const std::string& t) {
          if (t.size() >= 2 && std::string("unadjusted").rfind(t, 0) == 0) return std::string("unadj");
          if (!t.empty() && std::string("robust").rfind(t, 0) == 0) return std::string("robust");
          if (t.size() >= 2 && std::string("cluster").rfind(t, 0) == 0) return std::string("cluster");
          return t;
        };
        if (k.rfind("vce", 0) == 0 && !v.isBool) vceType = covtype(tok);
        else if (!k.empty() && std::string("robust").rfind(k, 0) == 0) vceType = "robust";
        else if (k.size() >= 2 && std::string("cluster").rfind(k, 0) == 0) vceType = "cluster";
        else if (k.size() >= 4 && std::string("wmatrix").rfind(k, 0) == 0 && !v.isBool) wmType = covtype(tok);
      }
      if (vceType.empty()) vceType = method == "gmm" ? (wmType.empty() ? "robust" : wmType) : "unadj";
      // ivreg hands [iw=] with robust or cluster() to _regress, which runs it; that
      // importance-weighted sandwich is not implemented here.
      if (iw && vceType != "unadj" && lowerM4(parsed.cmd) != "ivregress")
        return engineErrorBlockM4(
            "[" + *parsed.weightType + "=] with robust or cluster() is a valid Stata call that "
            "this version of PIET does not implement for `" + lowerM4(parsed.cmd) + "`.",
            "unsupported_option");
      // (vce(hac): the hac rule below answers first, r(498))
      if (iw && vceType != "unadj" && vceType != "hac")
        return stataRefusalM4b(method == "2sls" ? "iweights not allowed with option vce(" + vceType + ")"
                                                : std::string("iweights not allowed with option vce()"),
                               101);
      ivWtype = iw ? "iw" : "fw";
    }
    // xtivreg2's fe and ivreghdfe are the absorbed fits that admit them: the within
    // transform uses the weighted group means (xtivreg2), then the
    // weighted 2SLS (BUG-1283). ivregress's own absorb() projects with the weighted group
    // means and adds back the weighted means (_hdfe_map's project_var), and its liml
    // fits every cross-product weighted (ivregress_liml, _ivregress_liml__crossprod).
    const bool ivregressOwn = stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress";
    if (ivWtype.empty() || (isLiml && !ivregressOwn) ||
        (sawAbsorb && !xtivreg2Typed && stataCmd != "ivreghdfe" && !ivregressOwn)) {
      return engineErrorBlockM4(
          "[" + *parsed.weightType + "=] is a valid Stata weight that this version of PIET does not "
          "implement for `" + stataCmd + "`" + (sawAbsorb ? " together with absorbed fixed effects" : "") +
              " (aweight and pweight are implemented for the unabsorbed 2SLS/GMM fit).",
          "unsupported_option");
    }
  }
  bool ivVceUnadjusted = false;  // vce(unadjusted) typed (ivregress)
  int ivHacLag = -1;             // vce(hac bartlett #) (ivregress 2sls)
  // The engine's liml now takes --vcov hc1 and --vcov cluster --cluster C, the
  // robust/cluster sandwich of ivregress liml (score rows (P_Z X)_i u_i,
  // `small` rescale); w2t_boottest_family.log:1060-1075 D2 `ivregress liml ...,
  // vce(cluster id)` x1 se .0647215. Multiway clustering stays refused for liml
  // (Stata's multiway-cluster liml path is not implemented).
  {
    // BUG-1278: ivregress's own parser refuses a cluster variable that is not in
    // the data (r(198) under vce(), r(111) under cluster()), not the engine's
    // "[missing_column]", and vce() with cluster(). Not ivreg's: Stata's ivreg
    // refuses vce() outright and words cluster() as regress does (r(198));
    // ivreghdfe's is not measured. vce(cluster a b) is multiway here.
    if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
      if (auto bad = clusterSpecRefusalM4(parsed, session, ClusterOptParserM4::kIvregress,
                                          /*multiwayVceRefused=*/false))
        return *bad;
    }
    // ivregress's vce(unadjusted) (any abbreviation down to `un`) is its default iid VCE
    // (bank a383689a `ivregress gmm ..., wmatrix(robust) vce(unadjusted)`).
    if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
      for (auto& [k, v] : pv.opts) {
        if ((k != "vce" && k != "vcov") || v.isBool) continue;
        std::string tok = lowerM4(trimM4(v.strValue));
        if (tok.size() >= 2 && std::string("unadjusted").compare(0, tok.size(), tok) == 0) {
          v.strValue = "iid";
          ivVceUnadjusted = true;
        }
        // vce(hac bartlett|nwest #) on tsset data: the 2SLS fit's Newey-West variance
        // (bank 27a82094 `vce(hac nwest 2)` after `tsset t`: e(V)[2,2] 1795378.85, e(vce)
        // `hac bartlett 2`, e(vcetype) HAC). The other kernels and `opt` lags are not
        // implemented.
        const std::vector<std::string> ht = splitTokensM4(tok);
        // vce(hac) admits only aweights, r(498) (ivregress_2sls, _gmm, _liml)
        if (!ht.empty() && ht[0] == "hac" && parsed.weightType.has_value()) {
          const std::string w = lowerM4(*parsed.weightType);
          const std::string full = w == "fw" ? "fweight" : w == "iw" ? "iweight" : w == "pw" ? "pweight"
                                   : w == "aw" ? "aweight" : w;
          if (full != "aweight")
            return stataRefusalM4b(full + "s not allowed with option vce(hac kernel)", 498);
        }
        if (!ht.empty() && ht[0] == "hac") {
          const bool bart = ht.size() == 3 && (ht[1] == "bartlett" || ht[1] == "nwest");
          char* end = nullptr;
          const long lagv = bart ? std::strtol(ht[2].c_str(), &end, 10) : -1;
          if (!bart || end == nullptr || *end != '\0' || lagv < 0 || method != "2sls" ||
              sawAbsorb || parsed.weightType.has_value() || !session.timevar.has_value() ||
              session.panelvar.has_value())
            return engineErrorBlockM4(
                "vce(" + trimM4(v.strValue) + ") is a valid Stata option that this version of PIET "
                "implements for `ivregress 2sls` only as vce(hac bartlett|nwest #), unweighted, "
                "on tsset time-series data.",
                "unsupported_option");
          ivHacLag = static_cast<int>(lagv);
          v.strValue = "iid";
        }
      }
    }
    VcovResult vr = vcovFromOpts(pv);
    if (vr.errored) {
      return vcovErrorBlockM4(vr);
    }
    if (vr.argv.empty() && ivWtype == "pw") vr.argv = {"--vcov", "hc1"};
    // ivreg2's gmm2s without robust/cluster is efficient GMM under homoskedasticity
    // (2SLS's estimate and variance); the engine's --gmm defaults to the robust weight.
    if (vr.argv.empty() && method == "gmm" && stataCmd == "ivreg2") vr.argv = {"--vcov", "iid"};
    if (isLiml) {
      for (size_t i = 0; i + 1 < vr.argv.size(); ++i) {
        if (vr.argv[i] == "--vcov" && vr.argv[i + 1] != "iid" && vr.argv[i + 1] != "hc1" &&
            vr.argv[i + 1] != "cluster") {
          return engineErrorBlockM4(
              "vce(" + vr.argv[i + 1] + ") is not supported for `ivregress liml` in this version "
              "of PIET -- the engine's liml computes the classical, robust and one-way cluster "
              "VCE only.",
              "unsupported_option");
        }
      }
    }
    for (const auto& a : vr.argv) argv.push_back(a);
    if (ivHacLag >= 0) {
      char dbuf[32];
      std::snprintf(dbuf, sizeof dbuf, "%.17g", session.delta.value_or(1.0));
      argv.insert(argv.end(), {"--hac-lag", std::to_string(ivHacLag), "--hac-time",
                               *session.timevar, "--hac-delta", dbuf});
    }
  }
  if (!ivWtype.empty()) {
    argv.push_back("--weight");
    argv.push_back(*parsed.weightVar);
    argv.push_back("--wtype");
    argv.push_back(ivWtype);
  }

  // ivreghdfe (including the `reghdfe ... (endog=instr), absorb()` alias)
  // reports the absorbed/cluster small-sample correction by default. cobra
  // `iv` exposes that convention explicitly as --small; plain ivregress must
  // retain its ASYMPTOTIC default. Until 2026-09-09 that distinction rode on
  // `allowAbsorb`, which made "accepts absorb()" and "reports small-sample SEs"
  // the same bit — so BUG-474's one-line flip moved ivregress's standard errors
  // (D1a/D1f selftest RED). `smallDefault` now carries the spelling's own
  // convention; `forceSmall` is `ivreg2 ..., small` arriving from runIvreg2,
  // which used to parse that flag and throw it away. Either reason is
  // sufficient and the flag is idempotent, so this is an OR.
  if (smallDefault || forceSmall) argv.push_back("--small");
  // ivregress ..., small under a multiway cluster: the built-in convention's
  // per-combination factors (engine FU-387;
  // w2s_multiway_class.log:880 mw_iv_c2s_se .0585934519606149).
  if (wantSmallOpt && method != "gmm" && !sawAbsorb) {
    for (size_t i = 0; i + 1 < argv.size(); ++i)
      if (argv[i] == "--vcov" && (argv[i + 1] == "twoway" || argv[i + 1] == "multiway")) {
        argv.push_back("--multiway-subset-factors");
        break;
      }
  }
  bool ivMultiway = false;
  for (size_t i = 0; i + 1 < argv.size(); ++i)
    if (argv[i] == "--vcov" && (argv[i + 1] == "twoway" || argv[i + 1] == "multiway")) ivMultiway = true;
  // Two-step GMM under a multiway cluster(): the engine builds its weight matrix from
  // the heteroskedasticity-robust meat whatever the cluster dimensions, a different
  // estimator (bank 7b19fa52 `ivreg2 ... gmm2s cluster(industry occupation)`:
  // e(rmse) 8.92 against the fit's 15.15).
  if (method == "gmm" && ivMultiway)
    return engineErrorBlockM4(
        "Two-step GMM with a multiway cluster() is a valid Stata call that this version of PIET "
        "does not implement (one-way cluster() and robust are implemented).",
        "unsupported_option");
  if ((wantFfirst || wantSavefirst) && ivMultiway) {
    return engineErrorBlockM4(
        "Options ffirst and savefirst are valid ivreg2 options that this version of PIET does not "
        "implement together with a multiway cluster() (ivreg2's two-way first-stage statistics are "
        "not computed).",
        "unsupported_option");
  }
  if (wantFirst || wantFfirst || wantSavefirst) argv.push_back("--savefirst");
  if (wantSavefirst && !savefprefix.empty()) {
    argv.push_back("--savefprefix");
    argv.push_back(savefprefix);
  }
  // ivreg2's two-way cluster variance is S1 + S2 - S12 left as it is (no repair of a
  // negative eigenvalue), so a coefficient whose variance comes out negative has a
  // missing standard error (w2d_uncovered.log:1866 ivreg2_cluster2_aw_030 `|.|`).
  if (ivreg2Typed && ivMultiway) argv.push_back("--multiway-no-psd-fix");
  // xtivreg2's ivreg2 call: dofminus(N_g) on the within-transformed data
  // (xtivreg2) -- a large-sample adjustment (rss/(N-N_g), robust meat
  // N/(N-N_g), cluster untouched), never a small-sample one (cobra iv --dofminus-fe).
  // Two-way clustering is not implemented there and is refused here.
  if (xtivreg2Typed && sawAbsorb) {
    if (ivMultiway || method == "gmm")
      return engineErrorBlockM4(
          "xtivreg2 with " +
              std::string(ivMultiway ? "a two-way cluster()"
                                     : "gmm2s (or its legacy spelling gmm) and robust or cluster()") +
              " is a valid Stata call that this version of PIET does not implement.",
          "unsupported_option");
    argv.push_back("--dofminus-fe");
  }

  // gmm sub-estimator (Stata `ivregress gmm`): efficient two-step GMM,
  // robust weight matrix + robust SEs by default; combines with --vcov
  // cluster for the cluster-robust GMM weight matrix (cobra iv's own doc).
  if (method == "gmm") argv.push_back("--gmm");
  // ivregress gmm's weight matrix and iteration (ivregress_gmm): wmatrix(robust |
  // cluster c | unadjusted) (default robust), the VCE defaulting to the weight matrix's
  // type; `igmm` repeats the GMM step until the coefficients and W change less than
  // eps() / weps() (1e-6) or iterate() (c(maxiter), 300) steps. Served combinations:
  // W and V of one type, and any W with vce(unadjusted) (V = N (Z'X W X'Z)^-1). Banks
  // 7683a729 `wmat(cluster rep78)`, c95c92bd `wmatrix(unadjusted)`, a383689a
  // `wmatrix(robust) vce(unadjusted)`, d7213410 `igmm`.
  std::string gmmWType, gmmWClust, gmmVType;  // robust | cluster | unadjusted
  std::set<std::string> gmmKeys;
  bool wantIgmm = false;
  std::optional<std::string> igmmIter, igmmEps, igmmWeps;
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
    auto prefixOf = [](const std::string& k, const char* full, size_t minLen) {
      const std::string f(full);
      return k.size() >= minLen && k.size() <= f.size() && f.compare(0, k.size(), k) == 0;
    };
    for (const auto& [k0, v] : parsed.opts) {
      const std::string k = lowerM4(k0);
      if (prefixOf(k, "wmatrix", 4)) {
        if (method != "gmm") return stataRefusalM4b("option " + k0 + "() not allowed", 198);
        if (v.isBool) return stataRefusalM4b("option wmatrix() incorrectly specified", 198);
        std::string rest;
        const std::string ty = canonicalVceType(v.strValue, &rest);
        const std::string tok = lowerM4(trimM4(v.strValue));
        if (ty == "robust" && rest.empty()) gmmWType = "robust";
        else if (ty == "cluster" && !rest.empty() && splitTokensM4(rest).size() == 1) {
          gmmWType = "cluster";
          gmmWClust = trimM4(rest);
        } else if (tok.size() >= 2 && std::string("unadjusted").compare(0, tok.size(), tok) == 0) {
          gmmWType = "unadjusted";
        } else if (tok.rfind("hac", 0) == 0) {
          return engineErrorBlockM4("wmatrix(hac ...) is a valid Stata option that this version of "
                                    "PIET does not implement for `ivregress gmm`.",
                                    "unsupported_option");
        } else {
          return stataRefusalM4b("option wmatrix() incorrectly specified", 198);
        }
        gmmKeys.insert(k0);
      } else if (prefixOf(k, "igmm", 1) && method == "gmm") {
        if (!v.isBool) return stataRefusalM4b("option " + k0 + "() not allowed", 198);
        wantIgmm = true;
        gmmKeys.insert(k0);
      } else if (method == "gmm" && !v.isBool &&
                 (prefixOf(k, "iterate", 4) || k == "eps" || k == "weps")) {
        (k == "eps" ? igmmEps : k == "weps" ? igmmWeps : igmmIter) = trimM4(v.strValue);
        gmmKeys.insert(k0);
      }
    }
    if (!wantIgmm && (igmmIter || igmmEps || igmmWeps))
      return stataRefusalM4b(std::string("option ") +
                                 (igmmWeps ? "weps()" : igmmIter ? "iterate()" : "eps()") +
                                 " not allowed with two-step GMM estimator",
                             198);
  }
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && method == "gmm") {
    // the VCE asked for: none (then the weight matrix's), vce(unadjusted), robust,
    // or one cluster variable
    std::string vArg, vClust;
    for (size_t i = 0; i + 1 < argv.size(); ++i) {
      if (argv[i] == "--vcov") vArg = argv[i + 1];
      if (argv[i] == "--cluster") vClust = argv[i + 1];
    }
    // no wmatrix(): the VCE's type, robust under vce(unadjusted) or none
    if (gmmWType.empty()) {
      if (vArg == "cluster" && splitTokensM4(vClust).size() == 1) {
        gmmWType = "cluster";
        gmmWClust = vClust;
      } else {
        gmmWType = "robust";
      }
    }
    if (vArg.empty()) {
      gmmVType = gmmWType;
      vClust = gmmWClust;
    } else if (vArg == "iid") {
      gmmVType = "unadjusted";
    } else if (vArg == "hc1") {
      gmmVType = "robust";
    } else if (vArg == "cluster" && splitTokensM4(vClust).size() == 1) {
      gmmVType = "cluster";
    } else {
      gmmVType = "other";
    }
    const bool sameType = gmmVType == gmmWType && (gmmWType != "cluster" || vClust == gmmWClust);
    if (!sameType && gmmVType != "unadjusted")
      return engineErrorBlockM4(
          "ivregress gmm with wmatrix(" + gmmWType + ") and a different vce() is a valid Stata "
          "call that this version of PIET does not implement (a weight matrix and VCE of one "
          "type, or vce(unadjusted), are served).",
          "unsupported_option");
    // drop the VCE arguments already pushed; the weight matrix's type decides them
    std::vector<std::string> kept;
    for (size_t i = 0; i < argv.size(); ++i) {
      if ((argv[i] == "--vcov" || argv[i] == "--cluster") && i + 1 < argv.size()) {
        ++i;
        continue;
      }
      kept.push_back(argv[i]);
    }
    argv = kept;
    if (gmmWType == "cluster") {
      // ivregress_gmm counts the clusters of the sample against [exog constant
      // instruments] before fitting: fewer is r(498) (the engine's check).
      // Its count is of the expanded lists (a factor term's every level combination,
      // base and empty cells included), which the engine counts over the sample.
      argv.insert(argv.end(), {"--vcov", "cluster", "--cluster", gmmWClust, "--gmm-cluster-count"});
    } else if (gmmWType == "unadjusted") {
      argv.insert(argv.end(), {"--vcov", "iid", "--gmm-ivregress-homo"});
    } else {
      argv.insert(argv.end(), {"--vcov", "hc1"});
    }
    // V = N (Z'X W X'Z)^-1 under vce(unadjusted) (and with the homoskedastic W)
    if (gmmVType == "unadjusted") argv.push_back("--gmm-efficient-vce");
    if (wantIgmm) {
      argv.insert(argv.end(), {"--gmm-iterate", igmmIter.value_or("300")});
      if (igmmEps) argv.insert(argv.end(), {"--gmm-eps", *igmmEps});
      if (igmmWeps) argv.insert(argv.end(), {"--gmm-weps", *igmmWeps});
    }
  }
  // ivreg2's gmm2s reports the efficient-GMM variance (X'Z W Z'X)^-1, not
  // ivregress gmm's sandwich on the final residuals (bank 4c6ea412, c81bd316,
  // c2d573b9).
  if (method == "gmm" && stataCmd == "ivreg2") argv.push_back("--gmm-efficient-vce");
  // ivregress drops an excluded instrument collinear with [endog exog constant]
  // (ivregress_check2collin); the engine checks it and refuses (r(481) when that leaves
  // the equation under-identified).
  // `perfect` (2sls and gmm; liml has no such option, r(198)) asks for no collinearity
  // check between the instrumented regressors and the excluded instruments, so a
  // "perfect" instrument is fitted (bank e45b3777 `ivregress 2sls price weight (mpg =
  // length turn), perfect`: the plain fit's numbers).
  bool wantPerfect = false;
  std::string perfectKey;
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
    for (const auto& [k, v] : parsed.opts) {
      const std::string lk = lowerM4(k);
      if (lk.size() < 3 || std::string("perfect").compare(0, lk.size(), lk) != 0) continue;
      if (isLiml || !v.isBool) return stataRefusalM4b("option " + k + " not allowed", 198);
      wantPerfect = true;
      perfectKey = k;
    }
  }
  // ivregress's specification checks, on the expanded lists and before any collinearity
  // check (every estimator; ivreg has none of them): a variable both exogenous and
  // endogenous; without `perfect` (liml never takes it) an endogenous regressor that is
  // also an excluded instrument; the depvar among the endogenous regressors, the
  // exogenous regressors or the instruments. Each is r(498). Under `perfect` the
  // endogenous regressor is its own instrument (the OLS fit).
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress") {
    if (auto bad = ivregressSpecRefusalM4b(iv, wantPerfect && !isLiml, session)) return *bad;
  }
  // Under `perfect` Stata still drops an instrument collinear with the exogenous
  // regressors and the constant or with an earlier instrument (l2 = 2*length in `(mpg =
  // length l2), perfect` is omitted and the fit runs).
  // liml runs the same check (ivregress_liml calls ivregress_checkcollin; cmd_liml
  // --inst-collin-check), never under `perfect`, which liml refuses.
  // With absorb() the engine runs these checks itself before the projection
  // (iv_absorb_meanshift); `perfect` still tells it to leave the instrumented
  // regressors out of the instrument check.
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && !sawAbsorb)
    argv.push_back(wantPerfect && !isLiml ? "--inst-collin-perfect" : "--inst-collin-check");
  else if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && wantPerfect && !isLiml)
    argv.push_back("--inst-collin-perfect");

  // keepsingletons (BS-068) — reghdfe's own option name. cobra `iv` DOES
  // expose --keep-singletons (live-verified, despite it not being printed
  // in `cobra iv`'s own usage banner); cobra `liml` has no FE machinery at
  // all (absorb() is already rejected above for it via !allowAbsorb, or
  // simply structurally unreachable for plain ivregress), so
  // keepsingletons is meaningless there — honest reject instead of a
  // silent no-op.
  bool sawKeepSingletons = false;
  for (const auto& [k, v] : parsed.opts) {
    if (k == "keepsingletons" && v.isBool && v.boolValue) sawKeepSingletons = true;
  }
  if (sawKeepSingletons) {
    if (isLiml) {
      return engineErrorBlockM4("option `keepsingletons` not allowed", "unsupported_option");
    }
    argv.push_back("--keep-singletons");
  }

  // 2SLS/GMM now supports --no-intercept. LIML and absorb() combinations
  // stay refused below, as does level(): those engine surfaces are absent.
  bool ivNoConstant = false;
  for (const auto& [k, v] : parsed.opts) {
    if ((k == "noconstant" || k == "nocons") && v.isBool && v.boolValue) {
      // The engine's 2SLS/GMM fit takes --no-intercept (w2d_uncovered.log
      // ivregress_nocons_ctl b[x1] 2.8397 / ivregress_nocons_vce_cluster_106);
      // LIML has no such surface and absorb() already removes the constant.
      // ivreghdfe: absorb() itself sets noconstant (the absorbed effects carry the
      // constant), so typing it as well is the same fit (bank afb05913 `absorb(rep78)
      // noconstant`: every stored result equals 906be622's `absorb(rep78)`).
      if (sawAbsorb && stataCmd == "ivreghdfe" && lowerM4(parsed.cmd) == "ivreghdfe") continue;
      if (isLiml || sawAbsorb) {
        return engineErrorBlockM4(
            "Option `" + k + "` is a valid Stata option that this version of PIET does not yet "
            "implement for `" + stataCmd + "` " +
                (isLiml ? std::string("with liml.") : std::string("together with absorb().")),
            "unsupported_option");
      }
      ivNoConstant = true;
      continue;
    }
    // ivreg2 and ivreghdfe draw their table at level(#) the same way (bank 749ad38b
    // ivreg2 `l(90)`: z, [90% conf. interval]; d5726474 ivreghdfe absorb() `l(90)`: t);
    // xtivreg2 accepts level(#) and still draws its limits at c(level) (bank 7d7de3e0
    // `fe l(90)` and 1be28616 `fe level(90)` print [95% conf. interval] -2.72...
    // 26.69...): xtivreg2.ado's estimation `syntax` has no Level(), the option goes
    // through `*` to the fit, and the table is ivreg2's replay, whose Level() defaults
    // to $S_level. Its level is therefore `set level`'s (set after this loop).
    if (k == "level" && !v.isBool &&
        (stataCmd == "ivregress" || stataCmd == "ivreg2" || stataCmd == "ivreghdfe" ||
         stataCmd == "xtivreg2")) {
      // ivregress / ivreg: the interval at level(#) is b -/+ crit*se on the fit's own
      // reference (z, or t(e(df_r)) under small / ivreg), set on the table below;
      // nothing else in the fit depends on it (bank 918bc860 `level(90)`, 019b7896
      // `level(99)`). Stata's cilevel range is 10..99.99 (r(198) outside).
      char* end = nullptr;
      const std::string t = strutil::trim(v.strValue);
      const double lv = std::strtod(t.c_str(), &end);
      if (t.empty() || end == nullptr || *end != '\0' || !(lv >= 10.0 && lv <= 99.99))
        return stataRefusalM4b("level() must be between 10 and 99.99 inclusive", 198);
      if (stataCmd != "xtivreg2") ivLevel = lv;
      continue;
    }
    if (k == "level" && !v.isBool) {
      return engineErrorBlockM4(
          "Option `level` is a valid Stata option that this version of PIET does not yet "
          // BUG-286: this used to say the engine "ignores --level", which is a
          // description of a WORSE behaviour than the real one and would send a
          // reader looking for a silent drop. Re-measured 2026-08-08:
          // `cobra iv ... --level 90` answers `unrecognized option '--level' for
          // 'iv'` (bad_input) with an empty result — it has no --level surface at
          // all. The reject PIET gives here is therefore the honest mirror of a
          // missing engine flag, not a guard against a silent drop.
          "implement for `" + stataCmd + "` (the engine's IV/LIML estimator has no --level "
          "surface — it answers `unrecognized option '--level' for 'iv'`).",
          "unsupported_option");
    }
  }
  if (ivNoConstant) argv.push_back("--no-intercept");
  // BUG-1998: xtivreg2's table at `set level`, whatever level() says (the note above)
  if (stataCmd == "xtivreg2" && session.level != 95) ivLevel = static_cast<double>(session.level);

  // kVocabIvFirst is the same registry slot as kVocabIvRegress (see their
  // registrations), so `first` is in this set; partial() joins it for ivreg2.
  std::unordered_set<std::string> known = kVocabIvFirst.known;
  if (partialAllowed) known.insert("partial");
  if (wantSmallOpt || hdfeSmallOpt) known.insert("small");
  if (wantPerfect) known.insert(perfectKey);
  if (ivDfabsorb)
    for (const auto& [k, v] : parsed.opts)
      if (v.isBool && k.size() >= 5 && std::string("dfabsorb").rfind(lowerM4(k), 0) == 0) known.insert(k);
  for (const auto& k : gmmKeys) known.insert(k);
  // 2sls with absorb(): the projection settings may be given as ivregress options
  // (parseIvregressAbsorbM4b read them); without absorb() they stay unknown, r(198).
  if (!ivAbsorb.terms.empty())
    for (const auto& [k0, v] : parsed.opts) {
      const std::string k = lowerM4(k0);
      auto ab = [&k](const char* full, size_t minLen) {
        const std::string f(full);
        return k.size() >= minLen && k.size() <= f.size() && f.compare(0, k.size(), k) == 0;
      };
      if ((!v.isBool && (ab("iterate", 4) || ab("tolerance", 3) || ab("apcriterion", 6))) ||
          (v.isBool && ab("nolog", 4)))
        known.insert(k0);
    }
  if (wantIgmm) {
    known.insert("nolog");
    known.insert("log");
  }
  // ivreg hands its unknown options to _regress, which takes a bare `f` and a bare `n`
  // and fits exactly the option-free model (bank a5b65296 `ivreg ..., f` and f9355750
  // `..., n`: every record and the whole output equal af8d994e's plain `ivreg`), while
  // `fi` and `no` are r(198) (ab851593, 16d17003).
  if (lowerM4(parsed.cmd) == "ivreg") {
    for (const auto& [k, v] : parsed.opts)
      if ((k == "f" || k == "n") && v.isBool) known.insert(k);
  }
  if (ivreg2Family) {
    known.insert("ffirst");
    known.insert("savefirst");
    known.insert("savefprefix");
  }
  // ivreghdfe without absorb(): an option its estimation syntax does not name falls into
  // the syntax's catch-all, which only an absorb() hands on (to reghdfe), so it is
  // ignored (bank 476b395 `ivreghdfe wage ttl_exp (tenure = age hours), n` and b4b97d0
  // `..., no`: the option-free fit, rc 0). An option ivreg2's syntax does name is not
  // dropped here: it is implemented above or refused below.
  std::vector<std::pair<std::string, eval::OptValue>> checkedOpts = parsed.opts;
  if (hdfeTypedOpt && !sawAbsorb) {
    checkedOpts.erase(std::remove_if(checkedOpts.begin(), checkedOpts.end(),
                                     [&known](const auto& kv) {
                                       return known.count(kv.first) == 0 &&
                                              !ivreghdfeSyntaxOptionM4(kv.first);
                                     }),
                      checkedOpts.end());
  }
  if (hdfeTypedOpt)
    for (const auto& kv : parsed.opts)
      if (isIvreghdfeResidKey(kv.first)) known.insert(kv.first);
  if (auto err = eval::rejectUnknownOptions(checkedOpts, known)) {
    return *err;
  }
  // residuals() is acted on with absorb() only (ivreghdfe's residual block sits in its
  // absorb() branch); a named variable must be new, as ivreghdfe confirms
  if (!sawAbsorb) hdfeResid = IvreghdfeResidRequest();
  if (!hdfeResid.name.empty()) {
    std::vector<std::string> terms = {iv.y};
    for (const auto* l : {&iv.endog, &iv.exog})
      terms.insert(terms.end(), l->begin(), l->end());
    if (auto bad = checkIvreghdfeResidRequest(session, hdfeResid, terms, splitTokensM4(feRaw)))
      return *bad;
  }

  // BUG-1189: reghdfe counts an absorbed effect redundant when it is nested in ANY
  // listed cluster variable (k3.do: absorb(id) cluster(id2 id3 id) gives _se[x1]
  // .17410222432235206 because id nests in the third), which the engine, fitting on
  // the first two, cannot see. Such a fit is refused: an effect nested in a listed
  // variable past the second (checked on every row where both are present, a
  // superset of the sample), or an absorb term that is not a plain numeric variable.
  if (!extraClusterVars.empty()) {
    auto refuseNested = [&](const std::string& why) {
      return engineErrorBlockM4(
          "ivreghdfe with three or more cluster variables (" + allClusterVars + ") is served "
          "when no absorbed effect is nested in a cluster variable past the second; " + why +
              ", which this version of PIET does not implement.",
          "unsupported_option");
    };
    Datastore* ds = session.datastore();
    if (ds == nullptr) return refuseNested("the data could not be read");
    for (const auto& f : splitTokensM4(feRaw)) {
      if (!ds->has(f) || ds->dtype(f) != "f64")
        return refuseNested("absorb term `" + f + "` is not a numeric variable");
      for (const auto& c : extraClusterVars) {
        if (!ds->has(c) || ds->dtype(c) != "f64")
          return refuseNested("cluster variable `" + c + "` is not numeric");
        const double* fv = ds->col(f).f64();
        const double* cv = ds->col(c).f64();
        std::map<double, double> seen;
        bool nested = true;
        for (int64_t i = 0; i < ds->nRows() && nested; ++i) {
          if (std::isnan(fv[i]) || std::isnan(cv[i])) continue;
          const auto [it, fresh] = seen.emplace(fv[i], cv[i]);
          if (!fresh && it->second != cv[i]) nested = false;
        }
        if (nested && !seen.empty())
          return refuseNested("`" + f + "` is nested in `" + c + "`");
      }
    }
  }

  // ivreg2 / xtivreg2: time-series operators read the session's tsset/xtset (xtivreg2's
  // fd runs on D. of every variable; bank f698ce75)
  if (ivreg2Family) {
    std::vector<std::string> tsToks = {iv.y};
    for (const auto* l : {&iv.exog, &iv.endog, &iv.instruments})
      for (const auto& t : *l) tsToks.push_back(t);
    if (translate::hasTsToken(tsToks)) argv = translate::injectTsContext(argv, session);
  }
  argv.push_back("--data");
  argv.push_back(*session.currentHbin());
  argv.push_back("--tidy");
  // e(sample) T2: `iv` writes the fit's admitted rows over the --data rows (its
  // own --keepif, FE singleton drops and listwise deletion included); installed
  // below, before setLastModel. `liml` writes its listwise sample the same way
  // (bank 447495d2 `ivregress liml ...`: e(sample) 74 rows).
  const std::vector<std::string> fitArgv = argv;  // captureFitFilterM4 reads the fit's own flags
  const std::string esampleValues = esampleFitArgs(session, argv, std::string(), 0);
  // eb-order T-P1: the fit's full e(V) (`iv` and, since BUG-1196, `liml` carry
  // --emit-v). Not recorded in fitArgv.
  argv.push_back("--emit-v");

  ojson raw;
  try {
    raw = runCobraJsonM4(argv);
  } catch (const CobraError& ce) {
    if (!esampleValues.empty()) cecon::native_unlink(esampleValues);
    // xtivreg2 (exit 198).
    if (ce.code == "cluster_spans_panel")
      return stataRefusalM4b("cluster option not supported if a panel spans more than one cluster",
                             198);
    // BUG-1269: ivreghdfe with absorb(), like reghdfe (linear_estimation.cpp runRegress),
    // calls an empty sample insufficient, r(2001), and so a one-row one, whose
    // single row the singleton drop removes (StataBE 19.5: `ivreghdfe y (x = w) if
    // x > 20, absorb(g)` and `if x == 1`); without absorb() it is r(2000).
    if (stataCmd == "ivreghdfe" && sawAbsorb && ce.code == "no_obs" &&
        std::string(ce.what()) == "no observations")
      return ojson(eval::errorBlock("engine_error", "insufficient observations", std::nullopt,
                                    std::nullopt, std::nullopt, std::string("r(2001)")));
    // ivregress drops an excluded instrument collinear with the exogenous regressors and
    // the constant (_rmcoll2list) and then counts: with as many instruments as
    // instrumented variables, the drop leaves the equation under-identified, r(481)
    // (bank c42fd466 `ivregress 2sls price weight (mpg=w2)` with w2 = 2*weight,
    // d46cb2ad `(mpg=one)` with one = 1). With more instruments Stata fits without the
    // dropped one, which the engine does not: that stays the engine's refusal.
    if (ce.code == "iv_not_identified")
      return stataRefusalM4b("equation not identified; must have at least as many instruments "
                             "not in the regression as there are instrumented variables",
                             481);
    // ivregress gmm, wmatrix(cluster c): fewer clusters than [exog constant instruments]
    // (ivregress_gmm's check before the fit).
    if (ce.code == "gmm_too_few_clusters")
      return stataRefusalM4b("insufficient number of clusters to compute GMM weighting matrix", 498);
    // ivregress absorb(): Stata counts instruments before the projection only, so an
    // instrument the absorbed terms take can leave the 2SLS fit rank-deficient; Stata's
    // pivoted QR then zeroes a coefficient. Not implemented.
    if (ce.code == "iv_absorb_underidentified")
      return engineErrorBlockM4(
          "ivregress with absorb() that takes an excluded instrument and leaves fewer instruments "
          "than instrumented regressors is a valid Stata call that this version of PIET does not "
          "implement (Stata identifies the equation before absorbing and then fits a rank-deficient "
          "model).",
          "unsupported_option");
    if (ce.code == "iv_instrument_collinear")
      return engineErrorBlockM4(
          "ivregress with an excluded instrument collinear with the regressors or another "
          "instrument is a valid Stata call that this version of PIET does not implement "
          "(Stata omits the instrument and fits on the others).",
          "unsupported_option");
    return engineErrorBlockM4(cobraErrorStrM4(ce), ce.code);
  }

  // partial(): drop the partialled-out regressors and the constant from the
  // reported fit (dropCoefsM4b). The model Wald statistic then covers the
  // remaining slopes: with one left it is that coefficient's own z^2 (ivreg2
  // reports F(1,57) 137.81 = 1.94039^2/.1611033^2 * 57/60, :978); with more the
  // joint test needs the covariance the reply does not carry, so it is not
  // reported rather than left describing the full model.
  std::set<std::string> partialled;
  if (wantPartial) {
    for (const auto& pv : partialVars) {
      if (pv == "_cons") continue;
      if (!raw.contains("coef") || !raw["coef"].is_object() || !raw["coef"].contains(pv)) {
        return engineErrorBlockM4("partial(): the fit has no coefficient for `" + pv + "`",
                                  "engine_error");
      }
      partialled.insert(pv);
    }
    partialled.insert("(intercept)");
    dropCoefsM4b(raw, partialled);
    raw.erase("chi2");
    raw.erase("chi2_df");
    if (raw.contains("coeftable") && raw["coeftable"].is_array() &&
        raw["coeftable"].size() == 1 && raw["coeftable"][0].contains("t") &&
        raw["coeftable"][0]["t"].is_number()) {
      const double t = raw["coeftable"][0]["t"].get<double>();
      raw["chi2"] = t * t;
      raw["chi2_df"] = 1;
    }
  }

  // first: one display text per endogenous regressor, built from the engine's
  // stage, then the stage is taken OUT of the cached reply -- `--savefirst`'s
  // first_stage/firsteqs are ivreg2's stored-estimate surface, which `first`
  // does not create (e(firsteqs) stays unset, as after a plain fit).
  ojson firstStages = ojson::array();
  std::vector<std::string> firstTexts;
  // The engine's stages as sent, before `first` below takes them out of the reply:
  // ffirst/savefirst/first all read e(first) from them, savefirst the stored estimates.
  const bool wantFirstMatrix = ivreg2Family && (wantFirst || wantFfirst || wantSavefirst);
  ojson savedFirst;
  if (wantFirstMatrix) {
    if (!raw.contains("first_stage") || !raw["first_stage"].is_object()) {
      return engineErrorBlockM4("ffirst/savefirst: the engine returned no first-stage estimates",
                                "engine_error");
    }
    savedFirst = raw["first_stage"];
    if (wantSavefirst && wantPartial) {
      return engineErrorBlockM4(
          "Option savefirst is a valid ivreg2 option that this version of PIET does not implement "
          "together with partial() (the stored first stages would have to be the partialled ones).",
          "unsupported_option");
    }
  }
  // BUG-1227: ivregress's own report takes its first stages; it is built below, once
  // e(sample) is installed (the R-squareds need the stage depvar's TSS over it).
  const bool firstReport = wantFirst && stataCmd == "ivregress" && reportOut != nullptr &&
                           lowerM4(parsed.cmd) != "ivreg";
  std::string firstVcov = "iid", firstClustvar;
  if (wantFirst) {
    if (!raw.contains("first_stage") || !raw["first_stage"].is_object()) {
      return engineErrorBlockM4("first: the engine returned no first-stage estimates",
                                "engine_error");
    }
    std::string clustvar;
    for (size_t i = 0; i + 1 < argv.size(); ++i) {
      if (argv[i] == "--cluster") clustvar = argv[i + 1];
    }
    std::string vcovArg = "iid";
    for (size_t i = 0; i + 1 < argv.size(); ++i) {
      if (argv[i] == "--vcov") vcovArg = argv[i + 1];
    }
    firstVcov = vcovArg;
    firstClustvar = clustvar;
    const std::set<std::string> instrSet(iv.instruments.begin(), iv.instruments.end());
    for (const auto& endogName : iv.endog) {
      if (!raw["first_stage"].contains(endogName)) continue;
      ojson fs = raw["first_stage"][endogName];
      if (!partialled.empty()) dropCoefsM4b(fs, partialled);
      std::vector<std::string> names;
      for (const auto& n : fs.value("names", ojson::array())) {
        if (n.is_string() && !partialled.count(n.get<std::string>())) {
          names.push_back(n.get<std::string>());
        }
      }
      if (stataCmd == "ivregress") {
        // ivregress lists the stage as exog, excluded instruments, _cons
        // (:894-896 x2 z1 _cons; w2d_uncovered.log:2070-2074 w1 w2 z1 z2 _cons);
        // the engine's order is ivreg2's (excluded instruments first), which is
        // what ivreghdfe prints (:1078-1079 z1 x2).
        std::vector<std::string> ordered;
        for (const auto& n : names)
          if (!instrSet.count(n) && n != "(intercept)") ordered.push_back(n);
        for (const auto& n : names)
          if (instrSet.count(n)) ordered.push_back(n);
        for (const auto& n : names)
          if (n == "(intercept)") ordered.push_back(n);
        names = ordered;
      }
      fs["names"] = names;
      if (!firstReport) firstTexts.push_back(firstStageTextM4b(fs, names, vcovArg, clustvar));
      firstStages.push_back(fs);
    }
    raw.erase("first_stage");
    raw.erase("firsteqs");
  }
  if (wantFirstMatrix) {
    raw.erase("first_stage");
    raw.erase("firsteqs");
    if (wantFfirst && !wantFirst) firstTexts.push_back(ffirstSummaryTextM4b(savedFirst, iv.endog));
  }

  // Small-sample statistics (`ivregress ..., small`, and Stata's `ivreg`, which is
  // `_regress` with instruments) are t/F referenced: e(df_r) is N-K, or G-1 under a
  // one-way cluster (bank af8d994e `ivreg`: df 71, crit invttail(71,.025); eb7250c9
  // cluster(rep78): df 4). The engine sends the residual df as dof_resid only, so the
  // table's reference distribution and e(df_r) had nothing to read. Absorbed and
  // multiway fits post their own df_r below.
  // ivregress's own absorb() (the mean-shifted fit) is the same: N - rank - df_a.
  if ((smallDefault || forceSmall) && stataCmd == "ivregress" &&
      (!sawAbsorb || (raw.is_object() && raw.contains("absorb_meanshift"))) &&
      raw.is_object() && !raw.contains("df_r")) {
    const std::string vt = raw.value("vcov_type", std::string());
    const bool oneWayCluster = vt.rfind("cluster", 0) == 0;
    const bool multiway = vt.rfind("twoway", 0) == 0 || vt.rfind("multiway", 0) == 0;
    if (oneWayCluster && raw.contains("n_clusters") && raw["n_clusters"].is_number() &&
        raw["n_clusters"].get<double>() > 1)
      raw["df_r"] = raw["n_clusters"].get<double>() - 1.0;
    else if (!oneWayCluster && !multiway && raw.contains("dof_resid") &&
             raw["dof_resid"].is_number())
      raw["df_r"] = raw["dof_resid"];
  }
  ojson block = cobraToEstimationM4(raw, cobraCmd, &session);
  // level(#) (ivregress / ivreg): the table's interval at the declared level on the
  // block's reference distribution (t(df_r) when the block carries a df_r, z otherwise).
  if (ivLevel.has_value() && block.contains("coeftable") && block["coeftable"].is_array()) {
    const double alpha = 1.0 - *ivLevel / 100.0;
    const bool hasDfR = block.contains("df_r") && block["df_r"].is_number() &&
                        block["df_r"].get<double>() > 0;
    const bool tRef = hasDfR && !isLiml;
    const bool tRefLiml = isLiml && (smallDefault || forceSmall) && hasDfR;
    // ivreg2 / ivreghdfe: t(e(df_r)) only for a small-sample fit (ivreghdfe's absorb()
    // default included), z otherwise
    // (ivreghdfe with absorb() reports t(e(df_r)): bank d5726474 `absorb(rep78) l(90)`
    // ll -84.71809 = b - invttail(62, .05) * se)
    double dfR = hasDfR ? block["df_r"].get<double>() : 0.0;
    // ivreg2 and ivreghdfe: their e(df_r) is posted with the e() contract further
    // down, so the block has none here; read it off the reply as that contract forms
    // it (ivreg2 small: N - K, or the cluster count less one under cluster()).
    if ((stataCmd == "ivreghdfe" || stataCmd == "ivreg2" || stataCmd == "xtivreg2") && !hasDfR) {
      const bool ivreg2Cluster = (stataCmd == "ivreg2" || stataCmd == "xtivreg2") &&
                                 raw.value("vcov_type", std::string()).rfind("cluster", 0) == 0;
      if (raw.contains("df_r") && raw["df_r"].is_number()) dfR = raw["df_r"].get<double>();
      else if (ivreg2Cluster && raw.contains("n_clusters") && raw["n_clusters"].is_number())
        dfR = raw["n_clusters"].get<double>() - 1.0;
      else if (raw.contains("dof_resid") && raw["dof_resid"].is_number())
        dfR = raw["dof_resid"].get<double>();
    }
    // xtivreg2 is ivreg2's table: z unless `small` (its block carries a df_r either way)
    const bool useT = (stataCmd == "ivreg2" || stataCmd == "xtivreg2")
                          ? (smallDefault || forceSmall) && dfR > 0
                      : stataCmd == "ivreghdfe" ? (sawAbsorb || smallDefault || forceSmall) && dfR > 0
                                                : (tRef || tRefLiml);
    const double crit = useT ? cecon::t_critical(alpha, dfR) : cecon::z_critical(alpha);
    for (auto& row : block["coeftable"]) {
      if (!row.is_object() || !row.contains("b") || !row["b"].is_number() || !row.contains("se") ||
          !row["se"].is_number() || !(row["se"].get<double>() > 0))
        continue;
      const double b = row["b"].get<double>(), se = row["se"].get<double>();
      row["ci_lo"] = b - crit * se;
      row["ci_hi"] = b + crit * se;
    }
    block["level"] = *ivLevel;  // the table's interval header (estimation-format.js)
  }
  // The LIML reply carries its residual dof whatever `small` says; without `small` the
  // fit is large-sample (z, no e(df_r): erased from the cached reply below), so the
  // block's table is too (bank 293a8a77 `ivregress liml price weight (mpg=length)`:
  // r(table) df row missing, crit 1.959964).
  if (isLiml && stataCmd == "ivregress" && !(smallDefault || forceSmall)) block.erase("df_r");
  // The first stages print ABOVE the IV table, which is where the estimation
  // block's `warnings` render (console.js renderEstimation); the structured
  // stages ride along under `first_stage` for any consumer that reads numbers.
  if (wantFirst || wantPartial || !firstTexts.empty()) {
    ojson notes = block.contains("warnings") && block["warnings"].is_array() ? block["warnings"]
                                                                             : ojson::array();
    for (const auto& t : firstTexts) notes.push_back(t);
    if (wantPartial) {
      std::string list;
      for (const auto& pv : partialVars)
        if (pv != "_cons") list += pv + " ";
      notes.push_back("Partialled-out: " + list + "_cons (total SS, model F/chi2 and R2s are after "
                      "partialling-out; small-sample adjustments count the partialled-out "
                      "variables in K)");
    }
    if (!notes.empty()) block["warnings"] = notes;
    if (wantFirst) block["first_stage"] = firstStages;
  }
  // Estimator label (task requirement): "ivregress 2sls"/"ivregress gmm"/
  // "ivregress liml"/"ivreghdfe" — independent of cobra's own raw
  // "estimator" field ("iv2sls"/"liml") and independent of whether the
  // ivreghdfe form was typed as `ivreghdfe` or as the `reghdfe (...)` paren
  // form (both compute the identical cobra iv --fe call).
  block["estimator"] = (stataCmd == "ivregress") ? ("ivregress " + method) : std::string("ivreghdfe");

  LastModel lm;
  lm.cobraCmd = cobraCmd;  // "iv" or "liml" — margins' kLinearCmds already
                           // anticipates "iv" (pre-existing) and now "liml"
                           // (this batch's addition, see runMargins above).
  // FU-748: e(cmd) is the command typed -- `ivreghdfe` after ivreghdfe
  // (w2t_boottest_family.log:1197 D3, :1282 D4), `ivregress` after ivregress
  // (:1047 D1, :1411 D6) -- where it read the engine's `iv`. Set only when the
  // typed word is the Stata command this path answers for (ivregress, ivreghdfe,
  // ivreg2, xtivreg2): `ivreg` and reghdfe's IV paren form reach here under
  // another name and keep the engine's spelling, as before.
  if (lowerM4(parsed.cmd) == stataCmd) lm.stataCmd = stataCmd;
  // Stata's pre-11 `ivreg` posts e(cmd) `ivreg` (ivreg.ado `est local cmd ivreg`).
  else if (lowerM4(parsed.cmd) == "ivreg" && stataCmd == "ivregress") lm.stataCmd = "ivreg";
  lm.y = iv.y;
  // Stata's own ivregress coefficient table lists ENDOGENOUS regressors
  // first, then exogenous (oracle-verified: D1b's table shows `beertax`
  // before `emppop` even though `emppop` was typed BEFORE the paren block)
  // — matches cobra iv's own coef-dict insertion order too. test/lincom/
  // margins/predict after an IV fit are a KNOWN coarse approximation
  // (cobra's own test/lincom/predict CLIs always re-fit as plain OLS from
  // --y/--x — they have no concept of endog/instruments/gmm at all; this is
  // a pre-existing, disclosed limitation shared by every non-feols
  // estimator already wired into LastModel, not something introduced here).
  lm.x = iv.endog;
  for (const auto& e : iv.exog) lm.x.push_back(e);
  // BETA Phase G (estat endogenous/overid wiring): preserve the role split
  // `lm.x` above discards — see LastModel's own comment (session_state.h).
  lm.ivEndog = iv.endog;
  lm.ivExog = iv.exog;
  lm.ivInstruments = iv.instruments;
  // ivregress's dropped excluded instruments (the engine's --inst-collin-check): one
  // collinear among the instruments stays in the list as `o.name`, one collinear with
  // the regressors leaves it (bank 28996157 `(mpg=length l2 turn)`: e(exog) `weight
  // length o.l2 turn`; 58c1c0aa `... in 1/4`: `weight length`, turn gone). Each is
  // announced "note: <name> omitted because of collinearity." above the table.
  std::vector<std::string> instNotes = ivAbsorb.notes;  // absorb()'s notes come first
  // vce(hac ...): "HAC" above the (lowercased) std. err. column (bank 27a82094)
  if (ivHacLag >= 0) block["vcetype"] = "HAC";
  // ivregress gmm: the header's "GMM weight matrix:" line (bank a9d50251 `Robust`,
  // 7683a729 `Cluster (rep78)`, c95c92bd `Unadjusted`), and igmm's iteration log above
  // the output unless nolog (bank d7213410 "Iteration 1: Change in beta =  3.485e-04
  // change in W =  1.417e-09").
  if (!gmmWType.empty()) {
    block["gmm_wmatrix_label"] = gmmWType == "cluster"    ? "Cluster (" + gmmWClust + ")"
                                 : gmmWType == "robust"   ? std::string("Robust")
                                                          : std::string("Unadjusted");
    bool nolog = false;
    for (const auto& [k0, v] : parsed.opts) {
      const std::string k = lowerM4(k0);
      if (k == "nolog" || k == "nolo") nolog = true;
      if (k == "log") nolog = false;
    }
    if (wantIgmm && !nolog && raw.is_object() && raw.contains("gmm_iter_log") &&
        raw["gmm_iter_log"].is_array()) {
      int it = 0;
      for (const auto& step : raw["gmm_iter_log"]) {
        ++it;
        if (!step.is_array() || step.size() != 2 || !step[0].is_number() || !step[1].is_number())
          continue;
        char buf[128];
        std::snprintf(buf, sizeof buf, "Iteration %d: Change in beta = %10.3e   change in W = %10.3e",
                      it, step[0].get<double>(), step[1].get<double>());
        instNotes.push_back(buf);
      }
    }
  }
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && raw.is_object() &&
      raw.contains("omitted") && raw["omitted"].is_array() && !sawAbsorb) {
    std::set<std::string> om, among;
    for (const auto& s : raw["omitted"])
      if (s.is_string()) om.insert(s.get<std::string>());
    if (raw.contains("omitted_among_inst") && raw["omitted_among_inst"].is_array())
      for (const auto& s : raw["omitted_among_inst"])
        if (s.is_string()) among.insert(s.get<std::string>());
    // an omitted included regressor (bank 18eb9e3d o.weight) comes first, as Stata's
    // _rmdcoll reports it before the instrument check; its row is b 0 `(omitted)`
    for (const auto& x : iv.exog)
      if (om.count(x)) instNotes.push_back("note: " + x + " omitted because of collinearity.");
    if (block.contains("coeftable") && block["coeftable"].is_array())
      for (auto& row : block["coeftable"]) {
        const std::string nm = row.value("name", std::string());
        if (om.count(nm) && row.value("b", 1.0) == 0.0 && row.value("se", 1.0) == 0.0)
          row["omitted"] = true;
      }
    std::vector<std::string> kept;
    for (const auto& z : iv.instruments) {
      if (!om.count(z)) {
        kept.push_back(z);
        continue;
      }
      instNotes.push_back("note: " + z + " omitted because of collinearity.");
      if (among.count(z)) kept.push_back("o." + z);
    }
    lm.ivInstruments = kept;
  }
  // ivregress absorb(): the regressors and instruments the projection left out (the
  // engine's absorb_omitted, endogenous, exogenous, then instruments). One collinear
  // before the projection is noted as Stata's own collinearity check notes it; then
  // come the dropped bare slope terms' notes; then the ones the absorbed terms and the
  // constant span, "omitted because of collinearity with the absorb variable" (one term
  // as typed) or "with one or more absorb variables". Each stays in its list as
  // `o.name` (a regressor's row b 0 `(omitted)`), as ivregress marks it.
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && sawAbsorb && raw.is_object()) {
    const std::string which = ivAbsorb.parsedTerms > 1 ? "one or more absorb variables" : "the absorb variable";
    std::vector<std::string> plainNotes, absorbNotes;
    std::set<std::string> omReg, omInst, goneInst;
    if (raw.contains("absorb_omitted") && raw["absorb_omitted"].is_array())
      for (const auto& o : raw["absorb_omitted"]) {
        if (!o.is_object()) continue;
        const std::string nm = o.value("name", std::string());
        if (o.value("absorbed", true))
          absorbNotes.push_back("note: " + nm + " omitted because of collinearity with " + which + ".");
        else
          plainNotes.push_back("note: " + nm + " omitted because of collinearity.");
        // block r: an instrument collinear with the regressors before the projection,
        // which leaves the list (ivregress's check before absorb())
        const std::string blk = o.value("block", std::string());
        (blk == "r" ? goneInst : blk == "z" ? omInst : omReg).insert(nm);
      }
    for (auto* lst : {&plainNotes, &ivAbsorb.dropNotes, &absorbNotes})
      instNotes.insert(instNotes.end(), lst->begin(), lst->end());
    if (block.contains("coeftable") && block["coeftable"].is_array())
      for (auto& row : block["coeftable"]) {
        const std::string nm = row.value("name", std::string());
        if (omReg.count(nm) && row.value("b", 1.0) == 0.0 && row.value("se", 1.0) == 0.0)
          row["omitted"] = true;
      }
    std::vector<std::string> keptInst;
    for (const auto& z : lm.ivInstruments)
      if (!goneInst.count(z)) keptInst.push_back(omInst.count(z) ? "o." + z : z);
    lm.ivInstruments = keptInst;
  }
  if (sawAbsorb && allowAbsorb) {
    if (!ivAbsorb.terms.empty()) lm.fe = ivAbsorb.terms;
    else
      for (const auto& f : splitTokensM4(feRaw)) lm.fe.push_back(f);
  }
  // liml included: its --vcov/--cluster are served now (cmd_liml, ivregress liml).
  for (size_t i = 0; i < argv.size(); ++i) {
    if (argv[i] == "--vcov" && i + 1 < argv.size()) lm.vcov = argv[i + 1];
    if (argv[i] == "--cluster" && i + 1 < argv.size()) {
      for (const auto& c : splitTokensM4(argv[i + 1])) lm.cluster.push_back(c);
    }
  }
  lm.depvar = block.value("depvar", "");
  // ivreghdfe's e(vce) is ivreg2's spelling (ivreghdfe.ado posts ivreg2's
  // `vce`): `robust cluster` for one cluster variable, `robust two-way cluster`
  // for two, `robust` under vce(robust), and none for the default
  // (w2l_vce_shape_det.log ivreghdfe_ctl_cluster `|robust cluster|Robust|30|`,
  // :3340 ivreghdfe_vce_c2 `|robust two-way cluster|Robust|7|`, :3508
  // ivreghdfe_empty_cluster `0|ivreghdfe|||.|180`).
  if (lm.stataCmd == "ivreghdfe") {
    if (lm.vcov == "cluster") lm.eVce = "robust cluster";
    else if (lm.vcov == "twoway") lm.eVce = "robust two-way cluster";
    else if (lm.vcov == "iid") lm.eVce = "";
  }
  captureFitFilterM4(lm, fitArgv);
  lm.dataPath = *session.currentHbin();
  (void)esampleInstallOnHead(session, esampleValues, raw, lm);  // e(sample) T2
  lm.result = raw;
  // ivregress: e(small) is the macro `small` under the option and empty
  // otherwise (never the engine's 0/1), and a multiway cluster posts no
  // e(N_clust) (w2s_multiway_class.log:811 mw_iv_c2_names `|.|.|3|180||`, :875
  // mw_iv_c2s_names `|.|6|3|180|small|`).
  const bool ivregressTyped = lm.stataCmd == "ivregress";
  // xtivreg2: e(small) is ivreg2's macro (posted below), and e(df_r) exists only
  // under `small`: N-K-N_g, or N_clust-1 under cluster (ivreg2;
  // probe fe_iid_small 28, fe_cl_small 9).
  if (xtivreg2Typed && sawAbsorb && lm.result->is_object()) {
    lm.result->erase("small");
    if (smallDefault || forceSmall) {
      ojson& rr = *lm.result;
      if (lm.vcov == "cluster" && rr.contains("n_clusters") && rr["n_clusters"].is_number())
        rr["df_r"] = rr["n_clusters"].get<double>() - 1.0;
      else if (rr.contains("dof_resid") && rr["dof_resid"].is_number())
        rr["df_r"] = rr["dof_resid"];
    }
  }
  if (ivregressTyped && lm.result->is_object()) {
    lm.result->erase("small");
    // Without `small` ivregress reports large-sample z and chi2 statistics and posts
    // no e(df_r); the engine's LIML reply carries its residual dof regardless (bank
    // 447495d2 `ivregress liml price weight (mpg=length turn)`: e(df_r) ., where it
    // read 71; ed138da9 vce(cluster industry) and 9b0d511c vce(robust) alike).
    if (!(smallDefault || forceSmall)) lm.result->erase("df_r");
    // The model test (postIvregressMacrosM4b): no e(chi2) under `small` (e(F) instead),
    // nor after liml / gmm with noconstant; e(chi2) reads fall back on this reply.
    if ((smallDefault || forceSmall) || (ivNoConstant && (method == "liml" || method == "gmm")))
      lm.result->erase("chi2");
    if (lm.vcov == "twoway" || lm.vcov == "multiway") {
      // `small`: e(df_r) is the smallest cluster count less one (mw_iv_c2s
      // df_r 6 with G = 30 and 7).
      if (wantSmallOpt && !lm.result->contains("df_r") && lm.result->contains("n_clusters") &&
          (*lm.result)["n_clusters"].is_number())
        (*lm.result)["df_r"] = (*lm.result)["n_clusters"].get<double>() - 1.0;
      lm.result->erase("n_clusters");
    }
  }
  // ivregress under a one-way cluster VCE posts e(rank) = the clustered V's rank,
  // rowsof(V) - diag0cnt(invsym(V)), beside the model-based e(rank_mb); e(df_m) and
  // e(chi2) keep the column count (bank 886292d4 `ivregress 2sls price weight
  // (mpg=length turn), vce(cluster c3)`, 3 clusters: rank 2, rank_mb 3, df_m 2, chi2
  // 110.34; bbd11114 `... i.sid (beertax = ...), vce(cluster sid)`: the state
  // dummies' and _cons's cluster scores vanish, rank 2 of 50). Cached reply only.
  if (ivregressTyped && lm.vcov == "cluster" && lm.result->is_object() &&
      lm.result->contains("e_V") && (*lm.result)["e_V"].is_object() &&
      (*lm.result)["e_V"].contains("matrix") && (*lm.result)["e_V"]["matrix"].is_array()) {
    const ojson& m = (*lm.result)["e_V"]["matrix"];
    const size_t k = m.size();
    bool ok = k > 0;
    std::vector<double> V(k * k, 0.0);
    for (size_t r = 0; ok && r < k; ++r) {
      ok = m[r].is_array() && m[r].size() == k;
      for (size_t c = 0; ok && c < k; ++c) {
        ok = m[r][c].is_number();
        if (ok) V[r * k + c] = m[r][c].get<double>();
      }
    }
    if (ok) {
      const double rankMb = (*lm.result).contains("k_vars") && (*lm.result)["k_vars"].is_number()
                                ? (*lm.result)["k_vars"].get<double>()
                                : static_cast<double>(k);
      (*lm.result)["rank_mb"] = rankMb;
      (*lm.result)["k_vars"] = std::min(rankMb, static_cast<double>(glmVceRank(V, k)));
      // A singular clustered V leaves the engine without a model chi2; Stata's is
      // `test` of every slope, which keeps the slopes a largest-pivot sweep of their V
      // block accepts (a pivot is dependent at <= 1e-9 of its own diagonal, the rule
      // glmVceRank measured) and inverts V on those. Bank bbd11114: chi2 1.8725753 on V
      // of rank 2 = the Wald statistic of 48.sid and 9.sid alone (an in-order invsym()
      // keeps beertax and unemp: 2.1039); e(df_m) still 49.
      ojson& rr = *lm.result;
      if (!(smallDefault || forceSmall) && !rr.contains("chi2") && rr["e_V"].contains("names") &&
          rr["e_V"]["names"].is_array() && rr["e_V"]["names"].size() == k &&
          rr.contains("coef") && rr["coef"].is_object()) {
        std::vector<size_t> sl;
        std::vector<double> bs;
        bool okb = true;
        for (size_t j = 0; j < k && okb; ++j) {
          const std::string nm = rr["e_V"]["names"][j].get<std::string>();
          if (nm == "(intercept)" || nm == "_cons") continue;
          okb = rr["coef"].contains(nm) && rr["coef"][nm].is_number();
          if (okb) {
            sl.push_back(j);
            bs.push_back(rr["coef"][nm].get<double>());
          }
        }
        if (okb && !sl.empty()) {
          const size_t q = sl.size();
          std::vector<double> A(q * q), d0(q);
          for (size_t a = 0; a < q; ++a)
            for (size_t c = 0; c < q; ++c) A[a * q + c] = V[sl[a] * k + sl[c]];
          std::vector<bool> left(q);
          for (size_t j = 0; j < q; ++j) {
            d0[j] = A[j * q + j];
            left[j] = d0[j] > 0.0;
          }
          std::vector<size_t> kept;
          for (;;) {
            size_t best = q;
            for (size_t j = 0; j < q; ++j) {
              if (!left[j]) continue;
              const double p = A[j * q + j];
              if (p <= 1e-9 * d0[j] || p < 1e-19) continue;
              if (best == q || p > A[best * q + best]) best = j;
            }
            if (best == q) break;
            kept.push_back(best);
            left[best] = false;
            const double p = A[best * q + best];
            const std::vector<double> row(A.begin() + static_cast<std::ptrdiff_t>(best * q),
                                          A.begin() + static_cast<std::ptrdiff_t>(best * q + q));
            for (size_t i = 0; i < q; ++i)
              for (size_t j = 0; j < q; ++j) A[i * q + j] -= row[i] * row[j] / p;
          }
          std::vector<std::vector<double>> Vk(kept.size(), std::vector<double>(kept.size()));
          for (size_t a = 0; a < kept.size(); ++a)
            for (size_t c = 0; c < kept.size(); ++c) Vk[a][c] = V[sl[kept[a]] * k + sl[kept[c]]];
          const auto G = e3::invsym(Vk);
          double chi2 = 0;
          for (size_t a = 0; a < kept.size(); ++a)
            for (size_t c = 0; c < kept.size(); ++c) chi2 += bs[kept[a]] * G[a][c] * bs[kept[c]];
          rr["chi2"] = chi2;
          rr["chi2_df"] = static_cast<double>(sl.size());
        }
      }
    }
  }
  // ivreghdfe's e(df_a) and e(df_r) (StataBE 19.5, BUG-1224: absorb(id) -> df_a 30, df_r
  // 148 = 180 - 2 - 30; absorb(id) cluster(id) -> df_a 0, df_r 29). df_a is reghdfe's
  // count of the absorbed coefficients (ivreghdfe HDFE.df_a), absorbedDofA's rule.
  // absorb() implies small (ivreghdfe), so e(df_r) is N - K - df_a, the
  // engine's dof_resid, or N_clust - 1 under cluster, N_clust being the smaller count of a
  // two-way cluster (ivreghdfe; the reply's n_clusters is that smallest).
  // Cached reply only (key == name fall-through), as after reghdfe.
  if (lm.stataCmd == "ivreghdfe" && sawAbsorb && lm.result->is_object()) {
    ojson& rr = *lm.result;
    if (const auto dfA = absorbedDofA(rr, "reghdfe")) rr["df_a"] = *dfA;
    const bool clustered = lm.vcov == "cluster" || lm.vcov == "twoway" || lm.vcov == "multiway";
    if (clustered && rr.contains("n_clusters") && rr["n_clusters"].is_number() &&
        rr["n_clusters"].get<double>() > 0)
      rr["df_r"] = rr["n_clusters"].get<double>() - 1.0;
    else if (!clustered && rr.contains("dof_resid") && rr["dof_resid"].is_number())
      rr["df_r"] = rr["dof_resid"];
  }
  // The small-sample e(rmse): sqrt(RSS / (N - K - sdofminus)), where the engine's
  // reply carries the asymptotic sqrt(RSS / N) whatever `small` says. K is the
  // posted coefficient count (_cons included when it is in e(b)); under ivreghdfe's
  // absorb() the absorbed coefficients are partialled out, sdofminus = e(df_a), and
  // at least the one constant when every absorbed category is nested in a cluster
  // variable (e(partial_ct) 1). Bank: b093f0fc `ivregress 2sls price weight
  // (mpg=length turn), small` 5691.836 = 5575.267 x sqrt(74/71); abbf51ac
  // noconstant: 74/72; 135149f2 ivreg2 `small` alike; 906be622 `ivreghdfe ...,
  // absorb(rep78)` 69/(69-2-5); 23841851 `... cluster(rep78)` (df_a 0) 69/(69-2-1);
  // ad940e9a absorb(rep78 foreign) 69/(69-2-6). Not under partial() or xtivreg2,
  // whose own dof conventions post their rmse. Cached reply only.
  if ((smallDefault || forceSmall) && !wantPartial && !xtivreg2Typed && lm.stataCmd != "ivreg" &&
      lm.result->is_object()) {
    ojson& rr = *lm.result;
    const auto numR = [&rr](const char* k) -> std::optional<double> {
      if (!rr.contains(k) || !rr[k].is_number()) return std::nullopt;
      return rr[k].get<double>();
    };
    // K is the model's rank (the residual dof N - rank of the fit), never the clustered
    // V's: under a one-way cluster VCE the block above has put that V-rank in k_vars
    // and kept the model rank as rank_mb (`..., small vce(cluster foreign)` with 2
    // clusters divides by N - 3 as b093f0fc does, not by N - 1).
    const auto n = numR("n_obs"), rmse = numR("rmse");
    const auto kv = numR("rank_mb") ? numR("rank_mb") : numR("k_vars");
    std::optional<double> sdof = 0.0;
    if (sawAbsorb) {
      auto dfA = numR("df_a");
      // every absorbed variable nested in a cluster variable: e(df_a) 0 (bank 0221736b
      // absorb(sid year) cluster(sid year): 336/(336-2-1)), a case absorbedDofA leaves.
      if (!dfA && rr.contains("absorbed") && rr["absorbed"].is_object() && !rr["absorbed"].empty() &&
          rr.contains("nested_fe") && rr["nested_fe"].is_array()) {
        size_t hit = 0;
        for (const auto& nmf : rr["nested_fe"])
          if (nmf.is_string() && rr["absorbed"].contains(nmf.get<std::string>())) ++hit;
        if (hit == rr["absorbed"].size()) dfA = 0.0;
      }
      sdof = (lm.stataCmd == "ivreghdfe" && dfA) ? std::optional<double>(std::max(*dfA, 1.0))
                                                 : std::nullopt;
      // ivregress absorb(): _cons is in K and the absorbed levels less one each are
      // charged (Stata's small-sample dfe N - rank - df_a).
      if (ivregressTyped && rr.contains("absorb_meanshift") && numR("df_absorbed"))
        sdof = numR("df_absorbed");
    }
    if (n && rmse && kv && sdof && *n - *kv - *sdof > 0)
      rr["rmse"] = *rmse * std::sqrt(*n / (*n - *kv - *sdof));
  }
  // ivregress's absorb() (Stata 19): e(k_absorb) the absorbed categories, e(df_a) one
  // fewer per absorbed variable, with no redundancy between them (StataBE 19.5, BUG-1501,
  // 180 rows: absorb(id) 30 / 29, absorb(id id2) 37 / 35, absorb(id id2 id3) 42 / 39, and
  // absorb(id id4) 33 / 31 with id4 nested in id; the same under vce(robust),
  // vce(cluster id) and [aw=]). e(absvar) is posted with the model below. Cached reply
  // only, like ivreghdfe's e(df_a) above.
  const bool ivregressAbsorb = ivregressTyped && sawAbsorb && !lm.fe.empty() &&
                               lm.result->is_object() && lm.result->contains("absorbed") &&
                               (*lm.result)["absorbed"].is_object() &&
                               (*lm.result)["absorbed"].size() == lm.fe.size();
  if (ivregressAbsorb) {
    ojson& rr = *lm.result;
    double kAbsorb = 0.0;
    bool ok = true;
    for (const auto& f : lm.fe) {
      ok = ok && rr["absorbed"].contains(f) && rr["absorbed"][f].is_number();
      if (ok) kAbsorb += rr["absorbed"][f].get<double>();
    }
    if (ok) {
      rr["k_absorb"] = kAbsorb;
      // e(df_a) = the sum of e(dfabsorb): the engine's df_absorbed (net of shared levels
      // under `dfabsorb`), levels - 1 summed otherwise.
      rr["df_a"] = rr.contains("df_absorbed") && rr["df_absorbed"].is_number()
                       ? rr["df_absorbed"].get<double>()
                       : kAbsorb - static_cast<double>(lm.fe.size());
    }
  }
  // savefirst: the first stages are stored BEFORE the parent posts (see
  // storeIvreg2FirstStageM4b); e(firsteqs) lists the names that were stored.
  std::string firstEqs;
  // xtivreg2's panel scalars (xtivreg2): N_g the groups in the
  // estimation sample, g_min/g_avg/g_max their row counts (unweighted for aw/pw).
  std::optional<XtivPanelM4b> xtPanel;
  if (xtivreg2Typed && sawAbsorb && session.panelvar.has_value() &&
      lm.esample == LastModel::EsampleState::kColumn) {
    try {
      Datastore* ds = session.datastore();
      const std::string& pv = *session.panelvar;
      if (ds != nullptr && ds->has(pv) && ds->dtype(pv) == "f64" && ds->has(kEsampleColumn)) {
        const double* idv = ds->col(pv).f64();
        const double* mk = ds->col(kEsampleColumn).f64();
        const double serial = static_cast<double>(lm.esampleSerial);
        std::map<double, int64_t> sizes;
        int64_t nIn = 0;
        for (int64_t i = 0; i < ds->nRows(); ++i)
          if (mk[i] == serial) {
            ++sizes[idv[i]];
            ++nIn;
          }
        if (!sizes.empty()) {
          XtivPanelM4b xp;
          xp.N_g = static_cast<double>(sizes.size());
          int64_t mn = sizes.begin()->second, mx = mn;
          for (const auto& [k, c] : sizes) {
            (void)k;
            mn = std::min(mn, c);
            mx = std::max(mx, c);
          }
          xp.g_min = static_cast<double>(mn);
          xp.g_max = static_cast<double>(mx);
          xp.g_avg = static_cast<double>(nIn) / xp.N_g;
          xp.clustered = lm.vcov == "cluster";
          xp.ivar = pv;
          xp.tvar = session.timevar.value_or(std::string());
          xtPanel = xp;
        }
      }
    } catch (const std::exception&) {
      // an unreadable frame leaves the panel scalars unposted (missing)
    }
  }
  if (wantSavefirst) {
    for (const auto& endogName : iv.endog) {
      if (!savedFirst.contains(endogName)) continue;
      const ojson& fs = savedFirst[endogName];
      // ivreg2 `capture est store`: a name Stata cannot store is skipped.
      if (!fs.value("stored", false)) continue;
      // ... and so is one whose store fails here (the parent posts regardless).
      if (storeIvreg2FirstStageM4b(fs, lm, session, xtPanel ? &*xtPanel : nullptr).has_value())
        continue;
      firstEqs += (firstEqs.empty() ? "" : " ") + fs.value("eqname", std::string());
    }
  }
  session.setLastModel(lm);
  if (ivregressTyped && wantSmallOpt) {
    session.eval.setEString("small", "small");
    session.noteEOnFit("small");
  }
  // BUG-1501: e(absvar), the absorbed variables in absorb() order (StataBE 19.5 "id id2",
  // "id4 id"; e(absvars) stays empty).
  if (ivregressAbsorb) {
    std::string absvar;
    for (const auto& f : lm.fe) absvar += (absvar.empty() ? "" : " ") + f;
    session.eval.setEString("absvar", absvar);
    session.noteEOnFit("absvar");
    postIvregressAbsorbM4b(session, raw, lm, iv, ivDfabsorb, ivAbsorb);
  }
  // BUG-1189: e(clustvar) names every listed cluster variable (k3.do `id id2 id3`);
  // the fit itself, and so lm.cluster, has the first two.
  if (!allClusterVars.empty()) {
    session.eval.setEString("clustvar", allClusterVars);
    session.noteEOnFit("clustvar");
  }
  // FU-28 (BUG-759): e(vce) after a default-VCE `ivregress 2sls` is
  // `unadjusted` (w2d_uncovered.log:2187 ivregress_first_2endog_ctl, :2323
  // ivregress_factors_ctl, :2403 ivregress_nocons_ctl, :2536
  // ivregress_exog_before_ctl); setLastModel() published lm.vcov's engine
  // spelling `iid`, which the replay machinery keys on, so only the macro store
  // is corrected (regress `ols` and xtreg ,fe `conventional` do the same).
  // robust -> `robust` and cluster -> `cluster` are already Stata's, with
  // e(vcetype) `Robust`; `unadjusted` keeps the empty e(vcetype) setLastModel
  // gave iid. gmm and liml defaults have no captured arm and are left alone.
  if (stataCmd == "ivregress" && (method == "2sls" || method == "liml") && lm.vcov == "iid") {
    session.eval.setEString("vce", "unadjusted");
  }
  // `ivregress gmm` with neither vce() nor wmatrix(): the weight matrix and the VCE are
  // both the heteroskedasticity-robust ones (bank a9d50251: e(vce) robust, e(vcetype)
  // Robust, e(wmatrix) robust), which the engine's --gmm computes under its default.
  if (stataCmd == "ivregress" && method == "gmm" && lm.vcov == "iid") {
    bool given = false;
    for (const auto& [k0, v] : parsed.opts) {
      const std::string k = lowerM4(k0);
      given = given || k.rfind("vce", 0) == 0 || k.rfind("wm", 0) == 0 || k.rfind("rob", 0) == 0 ||
              k == "r" || k.rfind("cl", 0) == 0;
    }
    if (!given) {
      for (const auto& [nm, v] : {std::pair<const char*, const char*>{"vce", "robust"},
                                  {"vcetype", "Robust"}, {"wmatrix", "robust"}}) {
        session.eval.setEString(nm, v);
        session.noteEOnFit(nm);
      }
      // e(J) is the engine's gmm_J (the step-1 weight matrix; bank a9d50251 .70484148),
      // not its hansen_j (.68377521, ivreg2's re-weighted J): postIvregressMacrosM4b.
    }
  }
  session.lastEstBlock = block;
  // eb-order T-P1: e(V) is the fit's own covariance. Not after partial(): the
  // reported fit is not the one the engine's e_V describes, so e(V) stays the
  // named refusal there rather than a sub-block of another model's matrix.
  if (!wantPartial) session.attachFitCovariance(raw);
  // ivregress-escalars (w2j_e3_acreg.log:2148 I05_ivregress_ctl rss/tss/r2):
  // ivregress 2sls posts e(mss), the hidden e(tss), e(rss), e(r2),
  // e(r2_a) and e(df_m). The engine sends rmse = sqrt(RSS/N) (iv2sls.cpp, the
  // asymptotic scale whatever `small` says), so RSS = N*rmse^2; TSS is the
  // centred sum of squares of the depvar over e(sample). Published without absorb().
  // noconstant: e(tss) is the uncentred sum of squares, e(mss) = tss - rss, e(df_m) the
  // K regressors, and no e(r2)/e(r2_a) (bank c5b7a188 `..., noc`: tss 3447834321, rss
  // 453411227.98, df_m 2). [aw=]/[pw=]: the weights rescaled to sum to N, tss about the
  // weighted mean (bank 3abb5795 `[aweight=w]`: tss 623316809.8, rss = N rmse^2).
  const bool tssWeighted = ivWtype == "aw" || ivWtype == "pw";
  // absorb(): the engine's mean-shifted fit sends the projected depvar's centred sum of
  // squares (bank 0b7a672b: e(tss) 568436416.24, e(rss) 1244183759.91, e(mss) their
  // difference -675747343.67), and e(r2_a) charges the absorbed levels as well.
  const bool absorbMeanshift = sawAbsorb && raw.is_object() && raw.contains("absorb_meanshift");
  const double dfAbsorbed = absorbMeanshift && raw.contains("df_absorbed") &&
                                    raw["df_absorbed"].is_number()
                                ? raw["df_absorbed"].get<double>()
                                : 0.0;
  // [fw=]/[iw=]: the engine's weighted fit sends the frequency-weighted centred TSS
  // (bank 0390dc6d: e(tss) 1255099859.0, e(rss) = N rmse^2 with N 149).
  const bool tssCounts = (ivWtype == "fw" || ivWtype == "iw") && !ivNoConstant;
  if (stataCmd == "ivregress" && (!sawAbsorb || absorbMeanshift) &&
      (!parsed.weightType.has_value() || tssWeighted || tssCounts) &&
      lm.esample == LastModel::EsampleState::kColumn && raw.contains("rmse") &&
      raw["rmse"].is_number() && raw.contains("n_obs") && raw["n_obs"].is_number()) {
    try {
      const double N = raw["n_obs"].get<double>();
      // BUG-1088: the engine sends TSS. Summing it here from the working frame
      // wrote the whole frame to disk to read two columns; that stays only for
      // an engine that does not send it.
      std::optional<double> tssOpt;
      // (after absorb() the engine's TSS is the projected depvar's, weighted alike)
      if (!ivNoConstant && (!tssWeighted || absorbMeanshift) && raw.contains("tss_centred") &&
          raw["tss_centred"].is_number()) {
        if (N > 0) tssOpt = raw["tss_centred"].get<double>();
      } else if (Datastore* ds = session.datastore();
                 ds != nullptr && ds->has(lm.depvar) && ds->dtype(lm.depvar) == "f64" &&
                 ds->has(kEsampleColumn) &&
                 (!tssWeighted || (ds->has(*parsed.weightVar) &&
                                   ds->dtype(*parsed.weightVar) == "f64"))) {
        const double* yv = ds->col(lm.depvar).f64();
        const double* mk = ds->col(kEsampleColumn).f64();
        const double* wv = tssWeighted ? ds->col(*parsed.weightVar).f64() : nullptr;
        const double serial = static_cast<double>(lm.esampleSerial);
        double n = 0, sw = 0, sum = 0;
        for (int64_t i = 0; i < ds->nRows(); ++i)
          if (mk[i] == serial && !std::isnan(yv[i])) {
            const double w = wv != nullptr ? wv[i] : 1.0;
            ++n;
            sw += w;
            sum += w * yv[i];
          }
        if (n == N && n > 0 && sw > 0) {
          const double ybar = ivNoConstant ? 0.0 : sum / sw;
          const double scale = n / sw;  // weights rescaled to sum to N
          double tss = 0;
          for (int64_t i = 0; i < ds->nRows(); ++i)
            if (mk[i] == serial && !std::isnan(yv[i]))
              tss += (wv != nullptr ? wv[i] * scale : 1.0) * (yv[i] - ybar) * (yv[i] - ybar);
          tssOpt = tss;
        }
      }
      if (tssOpt.has_value()) {
        const double tss = *tssOpt;
        const double rmse = raw["rmse"].get<double>();
        const double rss = rmse * rmse * N;
        // K counts the fitted coefficients: an omitted (collinear) regressor's row is not
        // one (bank 18eb9e3d `... weight (x=length)`, x = weight+1: e(df_m) 1, e(r2_a)
        // on N - 2).
        double K = 0.0;
        if (block.contains("coeftable") && block["coeftable"].is_array())
          for (const auto& row : block["coeftable"])
            K += row.value("omitted", false) ? 0.0 : 1.0;
        // e(r2) = mss/tss and e(r2_a) = 1 - (rss/tss)(N-1)/(N-K), each missing when it
        // falls outside its range: 2sls posts neither when r2 < 0 and a negative r2_a
        // as missing (bank f8add582 `... if foreign==0`: r2 .0123937, r2_a .); gmm and
        // liml set r2 missing outside [0, 1] and r2_a from it (bank cf66faf8 `ivregress
        // gmm wage ...`: mss < 0, r2 and r2_a .).
        const double nanv = std::numeric_limits<double>::quiet_NaN();
        double r2 = 1 - rss / tss;
        double r2a = (K > 0 && N > K + dfAbsorbed) ? 1 - (1 - r2) * (N - 1) / (N - K - dfAbsorbed)
                                                   : nanv;
        if (method == "2sls") {
          if (r2 < 0) r2 = nanv;
          if (std::isnan(r2) || r2a < 0) r2a = nanv;
        } else {
          if (r2 < 0 || r2 > 1) r2 = nanv;
          if (std::isnan(r2)) r2a = nanv;
        }
        auto put = [&session](const std::string& nm, double v) {
          session.eval.setEScalar(nm, v);
          session.noteEOnFit(nm);
        };
        put("rss", rss);
        put("tss", tss);
        put("mss", tss - rss);
        if (ivNoConstant) {
          if (K > 0) put("df_m", K);
          session.eval.setEString("constant", "noconstant");
          session.noteEOnFit("constant");
        } else {
          put("r2", r2);
          if (K > 0 && N > K) put("r2_a", r2a);
          if (K > 0) put("df_m", K - 1);
        }
      }
    } catch (const std::exception&) {
      // a frame that cannot be read leaves these e() scalars unposted (missing)
    }
  }
  // BUG-1227: ivregress's `first` report (the "First-stage
  // regressions" title and its rule, then per endogenous regressor a blank line, the
  // stage's header, a blank line and its table). Each stage's TSS is its depvar's
  // sum of squares over e(sample) (centred unless the stage has no constant), read as
  // e(tss) is above, and only when the mask holds the stage's own row count.
  if (firstReport) {
    auto sumSq = [&](const std::string& var, double nExpect, bool centred) -> double {
      try {
        Datastore* ds = session.datastore();
        if (ds == nullptr || lm.esample != LastModel::EsampleState::kColumn ||
            parsed.weightType.has_value() || !ds->has(var) || ds->dtype(var) != "f64" ||
            !ds->has(kEsampleColumn))
          return std::nan("");
        const double* v = ds->col(var).f64();
        const double* mk = ds->col(kEsampleColumn).f64();
        const double serial = static_cast<double>(lm.esampleSerial);
        double n = 0, sum = 0;
        for (int64_t i = 0; i < ds->nRows(); ++i)
          if (mk[i] == serial && !std::isnan(v[i])) {
            ++n;
            sum += v[i];
          }
        if (n == 0 || n != nExpect) return std::nan("");
        const double mean = centred ? sum / n : 0.0;
        double tss = 0;
        for (int64_t i = 0; i < ds->nRows(); ++i)
          if (mk[i] == serial && !std::isnan(v[i])) tss += (v[i] - mean) * (v[i] - mean);
        return tss;
      } catch (const std::exception&) {
        return std::nan("");
      }
    };
    std::string text = "\nFirst-stage regressions\n-----------------------\n";
    for (const auto& fs : firstStages) {
      std::vector<std::string> names;
      for (const auto& n : fs.value("names", ojson::array()))
        if (n.is_string()) names.push_back(n.get<std::string>());
      const double nObs =
          fs.contains("n_obs") && fs["n_obs"].is_number() ? fs["n_obs"].get<double>() : -1.0;
      const bool hasCons = std::find(names.begin(), names.end(), "(intercept)") != names.end();
      const double tss = sumSq(fs.value("depvar", std::string()), nObs, hasCons);
      text += "\n" + ivregressFirstHeaderM4b(fs, tss, hasCons) + "\n" +
              firstStageTableM4b(fs, names, firstVcov, firstClustvar) + "\n";
    }
    ojson rep;
    rep["type"] = "display";
    rep["text"] = text;
    *reportOut = rep;
  }
  // [aweight=]: the sum of the weights over e(sample) is announced first, ivregress in
  // %12.4e, ivreg (_regress) plainly (bank 3abb5795 `ivregress ... [aweight=w]`: "(sum of
  // wgt is   1.4900e+02)"; 7fd681c9 `ivreg ... [aweight=w]`: "(sum of wgt is 149)").
  if (ivWtype == "aw" && stataCmd == "ivregress" && reportOut != nullptr &&
      lm.esample == LastModel::EsampleState::kColumn && parsed.weightVar.has_value()) {
    try {
      Datastore* ds = session.datastore();
      if (ds != nullptr && ds->has(*parsed.weightVar) && ds->dtype(*parsed.weightVar) == "f64" &&
          ds->has(kEsampleColumn)) {
        const double* wv = ds->col(*parsed.weightVar).f64();
        const double* mk = ds->col(kEsampleColumn).f64();
        const double serial = static_cast<double>(lm.esampleSerial);
        double sw = 0;
        for (int64_t i = 0; i < ds->nRows(); ++i)
          if (mk[i] == serial) sw += wv[i];
        char buf[64];
        if (lm.stataCmd == "ivreg")
          std::snprintf(buf, sizeof buf, "(sum of wgt is %.9g)", sw);
        else
          std::snprintf(buf, sizeof buf, "(sum of wgt is %12.4e)", sw);
        instNotes.insert(instNotes.begin(), buf);
      }
    } catch (const std::exception&) {
      // an unreadable frame leaves the note out
    }
  }
  // The dropped-instrument notes, ahead of everything else the fit prints.
  if (!instNotes.empty() && reportOut != nullptr) {
    std::string notes;
    for (const auto& n : instNotes) notes += (notes.empty() ? "" : "\n") + n;
    if (reportOut->is_object() && reportOut->contains("text") && (*reportOut)["text"].is_string()) {
      (*reportOut)["text"] = notes + "\n" + (*reportOut)["text"].get<std::string>();
    } else {
      ojson rep;
      rep["type"] = "display";
      rep["text"] = notes;
      *reportOut = rep;
    }
  }
  // ivreg2's identification statistics (ivreg2):
  // e(cdf) the Cragg-Donald F (one endogenous regressor: the first-stage F of the
  // excluded instruments; several: the minimum-eigenvalue statistic), e(rkf) the
  // Kleibergen-Paap rk Wald F under robust/cluster, and e(widstat) = rkf under
  // robust/cluster/kernel, else cdf (w2d_uncovered.log:1687 ivreg2_ffirst_ctl
  // `|128.5633117654573|` under cluster(g)). A statistic the engine did not compute
  // (a multiway cluster's rkf, say) stays unposted, i.e. missing.
  if (ivreg2Family && raw.is_object()) {
    auto put = [&session](const std::string& nm, double v) {
      if (!std::isfinite(v)) return;
      session.eval.setEScalar(nm, v);
      session.noteEOnFit(nm);
    };
    auto num = [&raw](const char* key) {
      return raw.contains(key) && raw[key].is_number() ? raw[key].get<double>() : std::nan("");
    };
    // xtivreg2's own e() over ivreg2's (xtivreg2): N_g, df_a = N_g,
    // df_b = ivreg2's df_m (K), df_m = N_g + K, or K under cluster ("FEs with cluster
    // don't use up degrees of freedom"), sigma_e = rmse, singleton, xtmodel, ivar,
    // tvar; ivreg2 posts dofminus(N_g) and sdofminus 0. StataBE probe
    // (impl_F2/stata_probe/probe.log fe_iid df_m 12, fe_cl_ffirst df_m 2).
    if (xtivreg2Typed && xtPanel) {
      // partial(varlist): the partialled regressors stay in ivreg2's K and are its
      // sdofminus (e(partial_ct)), though the table no longer shows them (bank
      // 18be4322 `xtivreg2 frate unemp (beertax = ...), fe partial(unemp)`: df_b 2,
      // df_m 50, sdofminus 1).
      double nPartial = 0.0;
      if (wantPartial)
        for (const auto& pv : partialVars)
          if (pv != "_cons") nPartial += 1.0;
      const double K = (block.contains("coeftable") && block["coeftable"].is_array()
                            ? static_cast<double>(block["coeftable"].size())
                            : std::nan("")) +
                       nPartial;
      put("N_g", xtPanel->N_g);
      put("df_a", xtPanel->N_g);
      put("df_b", K);
      put("df_m", xtPanel->clustered ? K : xtPanel->N_g + K);
      put("g_min", xtPanel->g_min);
      put("g_avg", xtPanel->g_avg);
      put("g_max", xtPanel->g_max);
      put("sigma_e", num("rmse"));
      put("rmse", num("rmse"));
      put("dofminus", xtPanel->N_g);
      put("sdofminus", nPartial);
      put("singleton", num("n_dropped_singletons"));
      // ivreg2's e(small) is `small` or empty and its e(vce) `robust cluster` /
      // `robust` / empty (probe R2 rows), not the engine's 0/1 and iid/hc1/cluster.
      const std::string vceMacro =
          lm.vcov == "cluster" ? "robust cluster" : (lm.vcov == "hc1" ? "robust" : "");
      const bool smallOn = raw.contains("small") && raw["small"].is_boolean() && raw["small"].get<bool>();
      for (const auto& [nm, v] :
           {std::pair<std::string, std::string>{"xtmodel", "fe"}, {"ivar", xtPanel->ivar},
            {"tvar", xtPanel->tvar}, {"predict", "xtivreg2_p"}, {"vce", vceMacro},
            {"small", smallOn ? "small" : ""}}) {
        session.eval.setEString(nm, v);
        session.noteEOnFit(nm);
      }
    }
  }
  if ((ivreg2Family || stataCmd == "ivreghdfe") && raw.is_object()) {
    auto put = [&session](const std::string& nm, double v) {
      if (!std::isfinite(v)) return;
      session.eval.setEScalar(nm, v);
      session.noteEOnFit(nm);
    };
    auto num = [&raw](const char* key) {
      return raw.contains(key) && raw[key].is_number() ? raw[key].get<double>() : std::nan("");
    };
    double cdf = std::nan("");
    if (iv.endog.size() == 1 && raw.contains("first_stage_F") && raw["first_stage_F"].is_object() &&
        raw["first_stage_F"].contains(iv.endog[0]) && raw["first_stage_F"][iv.endog[0]].is_number())
      cdf = raw["first_stage_F"][iv.endog[0]].get<double>();
    else if (iv.endog.size() > 1)
      cdf = num("cragg_donald_F");
    const bool robustVce = lm.vcov == "hc1" || lm.vcov == "cluster";
    const double rkf = robustVce ? num("kp_wald_F") : std::nan("");
    // xtivreg2: the identification statistics carry dofminus/sdofminus conventions
    // the engine's kp/cdf numbers are not verified against, so they stay unposted.
    if (ivreg2Typed) {
    put("cdf", cdf);
    put("rkf", rkf);
    put("widstat", robustVce ? rkf : (lm.vcov == "iid" ? cdf : std::nan("")));
    }
    if (ivreg2Typed && robustVce && iv.endog.size() == 1) {
      put("idstat", num("kp_lm"));
      put("idp", num("kp_lm_p"));
      put("iddf", num("kp_lm_df"));
    }
    // ivreg2's e() contract of a 2SLS fit (postIvreg2ContractM4b)
    const bool xtFe = xtivreg2Typed && xtPanel.has_value() && sawAbsorb;
    const bool hdfeTyped = stataCmd == "ivreghdfe" && lowerM4(parsed.cmd) == "ivreghdfe";
    // ivreghdfe's absorption bookkeeping (reghdfe's rule, for one or two absorbed
    // variables: ivreghdfe_native.cpp)
    std::vector<std::vector<double>> hdfeDof;
    bool hdfeOk = hdfeTyped && (!sawAbsorb || ivreghdfeDofTable(raw, lm.fe, hdfeDof));
    // an instrument or regressor the engine omitted (collinear) changes ivreg2's lists
    // and counts, which the contract does not model: nothing is posted then
    bool engineOmitted =
        (raw.contains("omitted") && raw["omitted"].is_array() && !raw["omitted"].empty()) ||
        (raw.contains("omitted_exog") && raw["omitted_exog"].is_array() &&
         !raw["omitted_exog"].empty());
    // ivreghdfe: excluded instruments dropped as collinear (and nothing else) are
    // modelled -- ivreg2 fits on the instruments it keeps and lists the dropped ones in
    // e(collin) and, marked o., in e(exexog0)/e(insts0) (bank f2ddfa28 `(beertax=spirits
    // s2), absorb(sid)` with s2 = spirits: exexog1 spirits, collin s2, exexog_ct 1)
    std::vector<std::string> hdfeKeptInst, hdfeDroppedInst;
    if (hdfeTyped && engineOmitted &&
        !(raw.contains("omitted_exog") && raw["omitted_exog"].is_array() &&
          !raw["omitted_exog"].empty())) {
      std::set<std::string> dropped;
      bool onlyInstruments = true;
      for (const auto& o : raw["omitted"]) {
        if (!o.is_string() ||
            std::find(iv.instruments.begin(), iv.instruments.end(), o.get<std::string>()) ==
                iv.instruments.end())
          onlyInstruments = false;
        else
          dropped.insert(o.get<std::string>());
      }
      for (const auto& z : iv.instruments)
        (dropped.count(z) ? hdfeDroppedInst : hdfeKeptInst).push_back(z);
      if (onlyInstruments && !hdfeKeptInst.empty()) engineOmitted = false;
      else hdfeDroppedInst.clear();
    }
    if ((ivreg2Typed || xtFe || (hdfeTyped && hdfeOk)) && method == "2sls" && !wantPartial &&
        !engineOmitted &&
        !parsed.weightType.has_value() &&
        !ivMultiway && (!sawAbsorb || xtFe || hdfeTyped) && !lm.depvar.empty() &&
        (lm.vcov == "iid" || lm.vcov == "hc1" || (lm.vcov == "cluster" && lm.cluster.size() == 1))) {
      // e(b) of a noconstant fit is read through the block's noconstant mark (set again
      // below for every IV fit)
      if (ivNoConstant && session.lastEstBlock.has_value() && session.lastEstBlock->is_object())
        (*session.lastEstBlock)["noconstant"] = true;
      Ivreg2ContractIn in;
      in.depvar = lm.depvar;
      in.endog = iv.endog;
      in.exog = iv.exog;
      in.exexog = iv.instruments;
      if (!hdfeDroppedInst.empty()) {
        in.exexog = hdfeKeptInst;
        in.exexogTyped = iv.instruments;
        in.exexogDropped = hdfeDroppedInst;
      }
      in.cons = !ivNoConstant;
      in.small = raw.contains("small") && raw["small"].is_boolean() && raw["small"].get<bool>();
      in.vce = lm.vcov;
      if (lm.vcov == "cluster") in.clusterVar = lm.cluster.front();
      in.first = wantFirst;
      if (xtFe) {
        in.ivar = xtPanel->ivar;
        in.dofminus = xtPanel->N_g;
        in.version = "01.0.17";
        in.predict = "xtivreg2_p";
        in.kpLm = num("kp_lm");
        in.kpWaldF = num("kp_wald_F");
      }
      if (hdfeTyped) {
        in.kpLm = num("kp_lm");
        in.kpWaldF = num("kp_wald_F");
        in.ivreg2cmd = "ivreghdfe";
        in.version = "04.1.11";
        in.predict = sawAbsorb ? "reghdfe_p" : "reghdfe";
        in.hdfeTags = true;
        if (sawAbsorb) {
          in.fe = lm.fe;
          in.dofTable = hdfeDof;
          double dfa = 0;
          for (const auto& r : hdfeDof) dfa += r[2];
          in.sdofminus = dfa > 0 ? dfa : 1.0;
          const double singles = num("n_dropped_singletons");
          put("N_full", num("n_obs") + (std::isfinite(singles) ? singles : 0.0));
          put("num_singletons", std::isfinite(singles) ? singles : 0.0);
          put("drop_singletons", sawKeepSingletons ? 0.0 : 1.0);
        }
      }
      in.firstStats = wantFirst || wantFfirst || wantSavefirst;
      (void)postIvreg2ContractM4b(session, lm, in, &block);
    }
    // Two-way cluster: e(N_clust) is the smaller count, and each dimension's own
    // (ivreg2; w2d_uncovered.log:1866 `|5|5|6|`).
    if (ivreg2Family && ivMultiway && raw.contains("n_clusters_by") && raw["n_clusters_by"].is_array() &&
        raw["n_clusters_by"].size() == 2) {
      for (size_t d = 0; d < 2; ++d)
        if (raw["n_clusters_by"][d].is_number())
          put("N_clust" + std::to_string(d + 1), raw["n_clusters_by"][d].get<double>());
    }
    // e(first): rows rmse ... APr2, one column per endogenous regressor
    // (ivreg2; posted with first, ffirst or savefirst).
    if (ivreg2Family && wantFirstMatrix) {
      static const std::vector<std::string> kRows = {
          "rmse", "sheapr2", "pr2", "F", "df", "df_r", "pvalue",
          "SWF", "SWFdf1", "SWFdf2", "SWFp", "SWchi2", "SWchi2p", "SWr2",
          "APF", "APFdf1", "APFdf2", "APFp", "APchi2", "APchi2p", "APr2"};
      eval::EvalMatrix m;
      m.rownames = kRows;
      m.data.assign(kRows.size(), {});
      bool complete = !iv.endog.empty();
      for (const auto& e : iv.endog) {
        if (!savedFirst.contains(e) || !savedFirst[e].contains("ffirst") ||
            !savedFirst[e]["ffirst"].is_array() || savedFirst[e]["ffirst"].size() != kRows.size()) {
          complete = false;
          break;
        }
        m.colnames.push_back(e);
        for (size_t r = 0; r < kRows.size(); ++r) {
          const ojson& v = savedFirst[e]["ffirst"][r];
          m.data[r].push_back(v.is_number() ? v.get<double>() : std::nan(""));
        }
      }
      if (complete) {
        session.eval.eMatrices.emplace_back("first", std::move(m));
        session.noteEOnFit("first");
      }
    }
    if (ivreg2Family && wantSavefirst) {
      session.eval.setEString("firsteqs", firstEqs);
      session.noteEOnFit("firsteqs");
    }
  }
  // A noconstant fit's e(b) has no `_cons` (resolveEMatrixFor's kNeedCons
  // reads this mark, as after `regress ..., noconstant`).
  if (ivNoConstant && session.lastEstBlock.has_value() && session.lastEstBlock->is_object())
    (*session.lastEstBlock)["noconstant"] = true;
  // Stata's ordered `: e(scalars)' after the built-in multiway 2SLS fit
  // (w2s_multiway_class mw_iv_c2_scalars); every other IV fit keeps the refusal.
  session.eNameContract.reset();
  if (stataCmd == "ivregress" && method == "2sls" && !ivNoConstant && !sawAbsorb &&
      !wantSmallOpt && !wantPartial && !parsed.weightType.has_value() &&
      (lm.vcov == "twoway" || lm.vcov == "multiway"))
    postENameListsIvregressM4(session, raw, lm.ivEndog.size());
  // ivregress's own macros; `ivreg` (routed here as 2sls) posts _regress's and its
  // ado's instead (bank af8d994e: no e(estimator), e(robust_prolog), e(marginsnotok)).
  if (stataCmd == "ivregress" && lm.stataCmd != "ivreg")
    postIvregressMacrosM4b(session, raw, method, iv, parsed, ivNoConstant);
  // ivregress gmm: the weight matrix and VCE as asked (see the argv block): e(wmatrix)
  // `robust` / `cluster <var>` / `unadjusted`, e(vce) its type (e(vcetype) Robust and
  // e(clustvar), e(N_clust) only for robust / cluster), e(S) only under a robust or
  // cluster VCE, e(iterations) the GMM steps (bank 9e16013c `wmatrix(cluster industry)
  // vce(cluster industry)`: N_clust 12; c95c92bd `wmatrix(unadjusted)`: vce unadjusted,
  // no e(S); 76156c16 `igmm wmatrix(cluster industry)`: 19 iterations).
  // vce(hac bartlett L) (bank 27a82094): e(vce) `hac bartlett 2`, e(vcetype) HAC,
  // e(hac_kernel) Bartlett, e(hac_lag) 2.
  if (ivHacLag >= 0) {
    session.eval.setEString("vce", "hac bartlett " + std::to_string(ivHacLag));
    session.noteEOnFit("vce");
    session.eval.setEString("vcetype", "HAC");
    session.noteEOnFit("vcetype");
    session.eval.setEString("hac_kernel", "Bartlett");
    session.noteEOnFit("hac_kernel");
    session.eval.setEScalar("hac_lag", static_cast<double>(ivHacLag));
    session.noteEOnFit("hac_lag");
  }
  if (!gmmVType.empty()) {
    auto putS = [&session](const std::string& nm, const std::string& v) {
      session.eval.setEString(nm, v);
      session.noteEOnFit(nm);
    };
    putS("wmatrix", gmmWType == "cluster" ? "cluster " + gmmWClust : gmmWType);
    putS("vce", gmmVType);
    if (gmmVType == "unadjusted") {
      session.eval.eStrings.erase("vcetype");
      session.eval.eStrings.erase("clustvar");
      session.eval.eScalars.erase("N_clust");
      auto& store = session.eval.eMatrices;
      store.erase(std::remove_if(store.begin(), store.end(),
                                 [](const auto& p) { return p.first == "S"; }),
                  store.end());
    } else {
      putS("vcetype", "Robust");
    }
    if (raw.is_object() && raw.contains("gmm_iterations") && raw["gmm_iterations"].is_number()) {
      session.eval.setEScalar("iterations", raw["gmm_iterations"].get<double>());
      session.noteEOnFit("iterations");
    }
  }
  // ivregress `first`: the first stages stay in e() as e(b_<var>) and e(V_<var>),
  // columns `<var>:` exog, excluded instruments, _cons (row y1), and e(first) lists
  // the variables (bank 5348cb59 `ivregress 2sls price weight (mpg=length turn),
  // first`: e(first) mpg, e(b_mpg) 1 x 4 mpg:weight .. mpg:_cons, e(V_mpg) 4 x 4).
  if (stataCmd == "ivregress" && lowerM4(parsed.cmd) == "ivregress" && wantFirst &&
      !firstStages.empty())
    postIvregressFirstMatricesM4b(session, firstStages);
  if (lm.stataCmd == "ivreg") {
    postIvregEResultsM4b(session, raw, lm, iv, ivNoConstant, parsed);
    // The header's F is e(F): missing when the fit has fewer clusters than it needs.
    if (block.is_object() && block.contains("F")) {
      const double* eF = session.eval.eScalars.find("F");
      if (eF != nullptr && std::isnan(*eF)) {
        block["F"] = nullptr;
        if (block.contains("p_F")) block["p_F"] = nullptr;
      }
    }
  }
  // ivreghdfe's residuals() / residuals2 under absorb(): the fit's residuals on the
  // partialled-out data, saved and named in e(resid) (bank dc53a608 `absorb(rep78)
  // resid`: _reghdfe_resid made, e(resid) _reghdfe_resid)
  if (!hdfeResid.name.empty()) {
    const std::string wv = !ivWtype.empty() && parsed.weightVar.has_value() ? *parsed.weightVar : "";
    if (auto err = saveIvreghdfeResiduals(session, hdfeResid, iv.y, splitTokensM4(feRaw), wv))
      return *err;
  }
  return block;
}

ojson runIvRegress(const std::string& method, const eval::ParsedCommand& parsed, bool allowAbsorb,
                    const std::string& stataCmd, SessionState& session, bool smallDefault,
                    bool forceSmall) {
  return runIvRegress(method, parsed, allowAbsorb, stataCmd, session, smallDefault, forceSmall,
                      nullptr);
}

// ===========================================================================
// P7 — IV maximum likelihood: ivprobit / ivtobit
//
// `ivprobit ybin x1 (endog=z), vce(robust)` — the same `(endog = instruments)`
// varlist shape ivregress already parses, so parseIvParenM4 is reused rather
// than given a second, subtly different implementation.

// Install the engine's actual named full parameter vector/covariance. The
// displayed structural table stays compact; every stored coefficient reader
// sees the full equation stripe on the session block.
static bool postNamedMleFitM4b(SessionState& session, const ojson& raw) {
  if (!raw.contains("e_b") || !raw.contains("e_V") || !session.lastEstBlock.has_value()) return false;
  const auto& eb = raw["e_b"];
  const auto& ev = raw["e_V"];
  if (!eb.contains("names") || !eb.contains("values") || !ev.contains("names") ||
      !ev.contains("matrix") || eb["names"] != ev["names"]) return false;
  const size_t k = eb["names"].size();
  if (eb["values"].size() != k || ev["matrix"].size() != k) return false;
  eval::EvalMatrix b, V;
  b.rownames = {"y1"};
  b.data.emplace_back();
  ojson ct = ojson::array();
  for (size_t i = 0; i < k; ++i) {
    if (!eb["names"][i].is_string() || !eb["values"][i].is_number() ||
        !ev["matrix"][i].is_array() || ev["matrix"][i].size() != k) return false;
    const std::string name = eb["names"][i].get<std::string>();
    const double value = eb["values"][i].get<double>();
    const double se = std::sqrt(std::max(0.0, ev["matrix"][i][i].get<double>()));
    b.colnames.push_back(name);
    b.data[0].push_back(value);
    V.colnames.push_back(name);
    V.rownames.push_back(name);
    V.data.push_back(ev["matrix"][i].get<std::vector<double>>());
    ct.push_back(ojson{{"name", name}, {"b", value}, {"se", se}});
  }
  (*session.lastEstBlock)["coeftable"] = std::move(ct);
  (*session.lastEstBlock)["e_V"] = ev;
  session.eval.eMatrices.emplace_back("b", std::move(b));
  session.eval.eMatrices.emplace_back("V", std::move(V));
  return true;
}

// ivprobit's r(2000) refusals in Stata's words. The ado runs its collinearity and
// perfect-prediction check noisily under capture and then raises the code it got, so
// the check's own message prints first and r(2000)'s "no observations" after it
// (vs-stata bank 2eb95e73, groups rep78 == 1 and 2: "outcome does not vary; remember:"
// with its two indented lines, then "no observations"). The engine's message names the
// command and the code ("ivprobit: outcome ...; r(2000)"); the block keeps r(2000).
static ojson ivProbitRefusalText(ojson block, const std::string& cobraCmd) {
  if (cobraCmd != "ivprobit" || block.value("type", std::string()) != "error" ||
      eval::coarseRc(block) != "2000")
    return block;
  std::string msg = block.value("message", std::string());
  for (const std::string& head : {std::string("[engine_error] "), cobraCmd + ": "})
    if (msg.rfind(head, 0) == 0) msg.erase(0, head.size());
  const std::string tail = "; r(2000)";
  if (msg.size() >= tail.size() && msg.compare(msg.size() - tail.size(), tail.size(), tail) == 0)
    msg.erase(msg.size() - tail.size());
  std::string note;
  if (msg.rfind("outcome does not vary", 0) == 0)
    note = "outcome does not vary; remember:\n"
           "                                  0 = negative outcome,\n"
           "        all other nonmissing values = positive outcome";
  else if (msg.rfind("outcome = ", 0) == 0 && msg.find(" predicts data perfectly") != std::string::npos)
    note = msg;
  else
    return block;
  return ojson(eval::errorBlock("engine_error", note + "\nno observations", std::nullopt, std::nullopt,
                                std::nullopt, std::string("r(2000)")));
}

// BUG-1500: the two-step fit of runIvMl, `ivprobit ..., twostep`. The estimator
// has its own covariance and no ML option (StataBE 19.5, scratch-laneA2 feat/i1.do):
// vce(robust) / vce(cluster id) / vce(oim) are r(198) "vcetype robust not allowed",
// the `robust` and `cluster(id)` options r(198) "option robust not allowed" /
// "option cluster(id) not allowed", and vce(twostep) is the default. vce(bootstrap)
// and vce(jackknife) are served by Stata and refused here by name. After the fit
// Stata posts e(method) e(vce) "twostep", e(chi2type) "Wald", e(predict)
// "ivprobit_p", e(depvar) "ybe xe", e(exog) "x1 z2" (exogenous, then the
// instruments), e(endog) "xe" and e(properties) "b V"; the e() scalars come from
// the engine reply (chi2 df_m p_chi2 chi2_exog df_exog p_exog k_vars N_cds N_cdf).
// ivtobit's two-step form (vs-stata bank 991ddaf9 `ivtobit mpg trunk (weight = length
// displacement), ll(17) twostep`) takes the same path with tobit steps; its limits
// are already on argv.
static ojson runIvProbitTwostepM4b(const std::string& cobraCmd, const eval::ParsedCommand& parsed,
                                   SessionState& session, std::vector<std::string> argv,
                                   const IvParenResult& iv) {
  for (const auto& [k, v] : parsed.opts) {
    // The two-step estimator takes no ML option: ivprobit names the first one
    // (CheckTwostepOpts, "option nolog not allowed"), ivtobit says which options it
    // takes; both r(198).
    if (k == "nolog" || k == "log" || k == "iterate") {
      if (cobraCmd == "ivtobit")
        return stataRefusalM4b("two-step estimator only allows the first and level() options", 198);
      return stataRefusalM4b(
          "option " + (k == "iterate" ? "iterate(" + trimM4(v.strValue) + ")" : k) + " not allowed",
          198);
    }
    if (k == "robust") return stataRefusalM4b("option robust not allowed", 198);
    if (k == "cluster")
      return stataRefusalM4b(v.isBool ? std::string("option cluster not allowed")
                                      : "option cluster(" + trimM4(v.strValue) + ") not allowed",
                             198);
    if ((k == "vce" || k == "vcov") && !v.isBool) {
      const std::string raw = trimM4(v.strValue);
      const std::string word = lowerM4(raw.substr(0, raw.find_first_of(" \t,")));
      if (word == "twostep" && raw.find_first_of(" \t,") == std::string::npos) continue;
      if (word == "bootstrap" || word == "jackknife")
        return engineErrorBlockM4("Option `vce(" + word + ")` is a valid Stata option that this "
                                  "version of PIET does not implement for `" + cobraCmd + ", twostep`.",
                                  "unsupported_option");
      const std::string canon = canonicalVceType(raw, nullptr);
      return stataRefusalM4b("vcetype " + (canon.empty() ? word : canon) + " not allowed", 198);
    }
  }
  argv.push_back("--twostep");
  pushLevelIfGivenM4(parsed, argv);
  argv.push_back("--emit-v");
  ojson raw;
  ojson block = runP7Mle(cobraCmd, argv, session, &raw, /*recordSample=*/true);
  if (block.value("type", std::string()) == "error") return ivProbitRefusalText(block, cobraCmd);
  if (!postNamedMleFitM4b(session, raw))
    return engineErrorBlockM4("the two-step fit returned an incomplete parameter covariance");
  auto putE = [&](const char* name, const std::string& value) {
    session.eval.setEString(name, value);
    session.noteEOnFit(name);
  };
  // e(vce) is republished by every model install, as logit's `oim` (FU-30).
  session.eval.setEString("vce", "twostep");
  putE("method", "twostep");
  putE("chi2type", "Wald");
  putE("predict", cobraCmd + "_p");
  putE("properties", "b V");
  std::vector<std::string> exog(iv.exog);
  exog.insert(exog.end(), iv.instruments.begin(), iv.instruments.end());
  putE("depvar", iv.y + " " + joinSpaceM4(iv.endog));
  putE("exog", joinSpaceM4(exog));
  putE("endog", joinSpaceM4(iv.endog));
  // e(p), the model test's p-value; e(p) resolves from the reply's `p_F`, which a
  // chi2 test does not carry.
  if (raw.contains("p_chi2") && raw["p_chi2"].is_number()) {
    session.eval.setEScalar("p", raw["p_chi2"].get<double>());
    session.noteEOnFit("p");
  }
  ivml_detail::IvMlPostSpec spec;
  spec.cmd = cobraCmd;
  spec.twostep = true;
  for (const auto& [k, v] : parsed.opts) {
    if (k == "ll") spec.llGiven = true;
    if (k == "ul") spec.ulGiven = true;
    if (k == "first" && v.isBool && v.boolValue) spec.first = true;
  }
  ivml_detail::postIvMlResults(session, block, raw, spec);
  return block;
}

ojson runIvMl(const std::string& cobraCmd, const eval::ParsedCommand& parsed,
              SessionState& session) {
  if (!session.currentHbin().has_value()) return eval::noDataLoaded();
  // `in a/b`: folded into the fit's `if` as an observation-number condition
  // (inRangeConditionM4), as heckman does (vs-stata bank 3472f041 `ivprobit foreign mpg
  // (weight = length displacement) in 1/60`).
  if (parsed.inRange.has_value() && !parsed.inRange->empty()) {
    std::optional<std::string> eff;
    if (auto err = inRangeConditionM4(session, parsed, eff, cobraCmd)) return *err;
    eval::ParsedCommand folded = parsed;
    folded.ifExpr = eff;
    folded.inRange.reset();
    return runIvMl(cobraCmd, folded, session);
  }
  // BUG-1500: `ivprobit ..., twostep` / `ivtobit ..., twostep`, Newey's two-step
  // estimator (the engine's --twostep; cmds_ivml.cpp iv_twostep_reply).
  bool twostep = false;
  for (const auto& [k, v] : parsed.opts)
    if (k == "twostep" && v.isBool && v.boolValue) twostep = true;
  // ivprobit/ivtobit keep refusing exogenous regressors after the block: no
  // captured arm measures that spelling for them.
  IvParenResult iv = parseIvParenM4(parsed.varlist, /*exogAfterParen=*/false);
  // ivprobit.ado / ivtobit.ado (_iv_parse): `(x = )` is r(481) "no instrument
  // variables specified" (vs-stata bank d2722911 `ivprobit foreign mpg (weight = )`).
  if (iv.errored && iv.noInstruments)
    return stataRefusalM4b("no instrument variables specified", 481);
  if (iv.errored) return engineErrorBlockM4("syntax_error: " + cobraCmd + " " + iv.errorMsg,
                                            "syntax_error");
  // Fewer instruments than endogenous regressors: r(481) "equation not
  // identified; must have at least as many instruments not in the regression as
  // there are instrumented variables" (bank 0a8962ca `ivprobit foreign (weight
  // mpg = length)`). The counts are of the EXPANDED lists, as Stata counts them
  // (`length-displacement` is three instruments, `t*` every t-variable). A list
  // whose expanded length this check cannot know exactly (factor or time-series
  // operators, other wildcard forms) is not judged here: the fit's own path
  // answers for it.
  const auto expandedCount = [&session](const std::vector<std::string>& toks)
      -> std::optional<size_t> {
    for (const auto& t : toks) {
      if (t.find_first_of(".#()?~") != std::string::npos) return std::nullopt;
      const size_t star = t.find('*');
      if (star != std::string::npos && star + 1 != t.size()) return std::nullopt;
    }
    if (toks.empty()) return size_t{0};
    const loops::VarlistExpandResult ex = loops::expandVarlist(joinSpaceM4(toks), session);
    if (ex.isError) return std::nullopt;
    return ex.tokens.size();
  };
  const std::optional<size_t> nInst = expandedCount(iv.instruments);
  const std::optional<size_t> nEndog = expandedCount(iv.endog);
  if (nInst.has_value() && nEndog.has_value() && *nInst < *nEndog)
    return stataRefusalM4b(
        "equation not identified; must have at least as many instruments not in the regression "
        "as there are instrumented variables",
        481);
  std::vector<std::string> argv = {cobraCmd, "--y", iv.y};
  if (!iv.exog.empty()) {
    argv.push_back("--x");
    argv.push_back(joinCommaM4(iv.exog));
  }
  argv.push_back("--endog");
  argv.push_back(joinCommaM4(iv.endog));
  argv.push_back("--instruments");
  argv.push_back(joinCommaM4(iv.instruments));
  if (parsed.ifExpr.has_value()) {
    argv.push_back("--keepif");
    argv.push_back(*parsed.ifExpr);
  }
  if (cobraCmd == "ivtobit") {
    bool sawLimit = false;
    for (const auto& [k, v] : parsed.opts) {
      if ((k == "ll" || k == "ul") && !v.isBool) {
        argv.push_back(k == "ll" ? "--ll" : "--ul");
        argv.push_back(trimM4(v.strValue));
        sawLimit = true;
      } else if ((k == "ll" || k == "ul") && v.isBool && v.boolValue) {
        // Stata's bare `ll` / `ul`: censored at the outcome's minimum / maximum over
        // the estimation sample (ivtobit.ado; vs-stata bank b88f9e5e `ivtobit mpg trunk
        // (weight = length displacement), ll`), which the engine reads as min / max.
        argv.push_back(k == "ll" ? "--ll" : "--ul");
        argv.push_back(k == "ll" ? "min" : "max");
        sawLimit = true;
      }
    }
    if (!sawLimit)
      return engineErrorBlockM4("syntax_error: ivtobit requires at least one of ll()/ul()",
                                "syntax_error");
    // ll(a) ul(b) with a >= b censors every observation on one side: r(2000) "no
    // uncensored observations" (vs-stata bank 8c4e434f `ivtobit mpg trunk (weight
    // = length displacement), ll(30) ul(17)`).
    {
      std::optional<double> lo, hi;
      for (const auto& [k, v] : parsed.opts) {
        if ((k != "ll" && k != "ul") || v.isBool) continue;
        const std::string a = trimM4(v.strValue);
        char* end = nullptr;
        const double x = std::strtod(a.c_str(), &end);
        if (a.empty() || end == nullptr || *end != '\0') continue;
        (k == "ll" ? lo : hi) = x;
      }
      if (lo.has_value() && hi.has_value() && *lo >= *hi)
        return stataRefusalM4b("no uncensored observations", 2000);
    }
  }
  // [fweight=] [iweight=] [pweight=] (ivprobit.ado / ivtobit.ado `[fw pw iw]`; aw is
  // refused upstream, r(101)). The two-step estimator takes fweights only: ivprobit
  // "pweights not allowed with option twostep; only fweights may be used with option
  // twostep", ivtobit "may only use fweights with two-step estimator", both r(498). A
  // pweight takes the sandwich VCE (e(vce) robust; bank 13e8faa5).
  std::string wtypeShort;
  if (parsed.weightType.has_value() && parsed.weightVar.has_value() && !parsed.weightVar->empty()) {
    const std::string wt = lowerM4(*parsed.weightType);
    wtypeShort = (wt == "fw" || wt == "fweight")   ? "fw"
                 : (wt == "iw" || wt == "iweight") ? "iw"
                 : (wt == "pw" || wt == "pweight") ? "pw"
                                                   : "";
    if (wtypeShort.empty())
      return stataRefusalM4b(wt + " not allowed", 101);
    if (twostep && wtypeShort != "fw") {
      const std::string full = wtypeShort == "iw" ? "iweight" : "pweight";
      return stataRefusalM4b(cobraCmd == "ivtobit"
                                 ? std::string("may only use fweights with two-step estimator")
                                 : full + "s not allowed with option twostep; only fweights may be "
                                          "used with option twostep",
                             498);
    }
    argv.push_back("--weight");
    argv.push_back(*parsed.weightVar);
    argv.push_back("--wtype");
    argv.push_back(wtypeShort);
  }
  // The iteration log ([R] set iter): `log` and `nolog` exclude each other; PIET
  // draws no iteration log, so either one leaves the output as it is.
  {
    bool sawLog = false, sawNolog = false;
    for (const auto& [k, v] : parsed.opts) {
      if (k == "log" && v.isBool && v.boolValue) sawLog = true;
      if (k == "nolog" && v.isBool && v.boolValue) sawNolog = true;
    }
    if (sawLog && sawNolog) return stataRefusalM4b("options log and nolog may not be combined", 198);
  }
  if (twostep) return runIvProbitTwostepM4b(cobraCmd, parsed, session, std::move(argv), iv);
  // iterate(#): the most Newton steps of the joint fit; a fit stopped there is
  // posted at that iterate with e(converged) 0 and rc 0 (vs-stata bank 3cebabef
  // `ivprobit ..., iterate(2)`: e(ic) 2, e(converged) 0, e(rc) 0).
  bool iterateGiven = false;
  for (const auto& [k, v] : parsed.opts) {
    if (k != "iterate") continue;
    const std::string s = v.isBool ? std::string() : trimM4(v.strValue);
    char* end = nullptr;
    const long it = std::strtol(s.c_str(), &end, 10);
    if (s.empty() || end == nullptr || *end != '\0' || it < 0)
      return stataRefusalM4b("option iterate() incorrectly specified", 198);
    argv.push_back("--iterate");
    argv.push_back(std::to_string(it));
    iterateGiven = true;
  }
  // vce
  // FU-23 (BUG-756): ivprobit/ivtobit take the cluster VCE ONLY as
  // vce(cluster var). w2l_vce_shape.log refuses every other spelling r(198):
  // the cluster() option in any shape -- `cluster(id)` (ivprobit_ctl_cluster
  // "option cluster(id) not allowed"), bare `cluster`, `cluster()`,
  // `cluster(id id2)` -- a valued `robust(x1)`, `vce(cluster id id2)`
  // ("multiway cluster VCE not allowed"), `vce(cluster)` ("option vce(cluster
  // clustvar) incorrectly specified") and `vce(robust x1)` ("option vce()
  // incorrectly specified"); ivtobit alike. This loop used to fit a clustered
  // model for cluster(id), skip a bare `cluster` and `robust(x1)` (iid at rc 0),
  // drop the `x1` of vce(robust x1), and hand `id id2` to the engine as ONE
  // column name (rc 1).
  const VceShapesM4b vceShape = readVceShapesM4b(parsed);
  if (vceShape.cluster != OptShapeM4b::kAbsent) {
    return stataRefusalM4b(vceShape.cluster == OptShapeM4b::kBare
                               ? std::string("option cluster not allowed")
                               : "option cluster(" + vceShape.clusterRaw + ") not allowed",
                           198);
  }
  if (vceShape.robust == OptShapeM4b::kEmpty || vceShape.robust == OptShapeM4b::kOne ||
      vceShape.robust == OptShapeM4b::kMany) {
    return stataRefusalM4b("option robust(" + vceShape.robustRaw + ") not allowed", 198);
  }
  if (vceShape.vceType == "cluster" && vceShape.vceRest.size() > 1) {
    return stataRefusalM4b("multiway cluster VCE not allowed", 198);
  }
  if (vceShape.vceType == "cluster" && vceShape.vceRest.empty()) {
    return stataRefusalM4b("option vce(cluster clustvar) incorrectly specified", 198);
  }
  if ((vceShape.vceType == "robust" || vceShape.vceType == "hc1" || vceShape.vceType == "iid") &&
      !vceShape.vceRest.empty()) {
    return stataRefusalM4b("option vce() incorrectly specified", 198);
  }
  std::optional<std::string> vceVal;
  bool robustFlag = false;
  for (const auto& [k, v] : parsed.opts) {
    if ((k == "vce" || k == "vcov") && !vceVal.has_value())
      vceVal = v.isBool ? std::string() : v.strValue;
    else if (k == "robust" && v.isBool && v.boolValue)
      robustFlag = true;
  }
  std::string want, cvar;
  if (vceVal.has_value() && !vceVal->empty()) {
    // W1b: one canonicaliser (piet/handlers.h), measured abbreviation floors.
    std::string vceRest;
    const std::string lv = canonicalVceType(*vceVal, &vceRest);
    if (lv == "cluster") {
      want = "cluster";
      cvar = vceRest;
    } else {
      want = lv.empty() ? lowerM4(*vceVal) : lv;
    }
  } else if (robustFlag) {
    want = "robust";
  }
  if (wtypeShort == "pw" && (want.empty() || want == "iid")) want = "robust";
  if (!want.empty()) {
    if (want != "iid" && want != "robust" && want != "cluster")
      return engineErrorBlockM4(
          "Option `vce(" + want + ")` is a valid Stata option that this version of PIET does not "
          "implement for `" + cobraCmd + "`.", "unsupported_option");
    argv.push_back("--vce");
    argv.push_back(want);
    if (want == "cluster") {
      argv.push_back("--cluster");
      argv.push_back(cvar);
    }
  }
  pushLevelIfGivenM4(parsed, argv);
  argv.push_back("--emit-v");
  ojson raw;
  ojson block = runP7Mle(cobraCmd, argv, session, &raw, /*recordSample=*/true);
  if (block.value("type", std::string()) == "error") return ivProbitRefusalText(block, cobraCmd);
  if (!postNamedMleFitM4b(session, raw))
    return engineErrorBlockM4("the IV-ML fit returned an incomplete parameter covariance");
  ivml_detail::IvMlPostSpec spec;
  spec.cmd = cobraCmd;
  spec.vce = want == "robust" || want == "cluster" ? want : std::string();
  spec.iterate = iterateGiven;
  for (const auto& [k, v] : parsed.opts)
    if (k == "first" && v.isBool && v.boolValue) spec.first = true;
  for (const auto& [k, v] : parsed.opts) {
    if (k == "ll") spec.llGiven = true;
    if (k == "ul") spec.ulGiven = true;
  }
  ivml_detail::postIvMlResults(session, block, raw, spec);
  // ml's iteration limit c(maxiter) reached without convergence: r(430)
  // "convergence not achieved", the fit's results posted (as logit / probit); an
  // explicit iterate(#) that stops the fit is rc 0.
  if (!iterateGiven && raw.contains("converged") && raw["converged"].is_boolean() &&
      !raw["converged"].get<bool>()) {
    // The table is drawn above the error (vs-stata bank 2eb95e73, group rep78 == 5:
    // the coefficient table, then r(430)). The ado posts e(cmdline) only after its
    // convergence check, so none is left (the same cell: no e(cmdline); the
    // dispatcher's default one is not written for e(rc) 430, postDefaultCmdline).
    // The block's `rc` says the line ends r(430): the table carries no "Warning:
    // Convergence not achieved." footer, the error follows it.
    block["rc"] = 430;
    return ojson::array({block, ojson(eval::errorBlock("engine_error", "convergence not achieved", std::nullopt,
                                                       std::nullopt, std::nullopt, std::string("r(430)")))});
  }
  return block;
}

// ===========================================================================
// reg3 (BS-065): `reg3 (y1 x1 x2) (y2 x3 y1) [(y3 ...) ...] [, sure]`


}  // namespace piet::handlers
