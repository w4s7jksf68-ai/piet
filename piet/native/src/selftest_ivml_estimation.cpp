// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivprobit / ivtobit (estimation/instrumental_variables.cpp runIvMl,
// estimation/ivml_results.cpp; the engine's cmds_ivml.cpp, src/estimators/ivml.h)
// against the 2026-11-10 StataBE 19.5 truth bank on auto.dta; each arm names its cell.
//
// The fit follows Stata's optimizer from Stata's starting values, so e(ilog), e(ic)
// and the converged point are Stata's own: ivtobit starts its reduced form from a
// regression over every row with the endogenous regressor, the exogenous regressors
// and the instruments present (ivtobit.ado's `sureg` has no `if`), which is what
// moves the `if price > 4000` fit (23360a32) onto Stata's iterate.
#include "selftest_feature_cases.h"
#include "selftest_support.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "io/win_compat.h"
#include "piet/dispatcher.h"
#include "piet/display_hardening.h"  // evalScalarExpr: e() scalars as a do-file reads them
#include "piet/eval/errors.h"
#include "piet/session_state.h"

using piet::selftest::check;
using piet::selftest::skip;

void testIvMlEstimation() {
  std::printf("[selftest] --- ivprobit / ivtobit: e() contract, starts, options (vs-stata bank) ---\n");
  namespace fs = std::filesystem;
  std::string autoDta = std::string(piet::selftest::selftestSourceFile());
  const auto pos = autoDta.rfind("/piet/native/src/selftest.cpp");
  autoDta = pos == std::string::npos ? std::string("tests/validate/dta_fixtures/auto_118.dta")
                                     : autoDta.substr(0, pos) + "/tests/validate/dta_fixtures/auto_118.dta";
  if (!std::ifstream(cecon::to_native_path(autoDta)).good()) {
    const char* vd = std::getenv("COBRA_VALIDATE_DIR");
    autoDta = std::string(vd ? std::string(vd) : piet::selftest::selftestValidateDir()) +
              "/dta_fixtures/auto_118.dta";
  }
  if (!std::ifstream(cecon::to_native_path(autoDta)).good()) {
    skip("ivprobit / ivtobit vs the bank", "auto fixture not found at " + autoDta);
    return;
  }
  const std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_ivml").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);

  struct Fit {
    std::string rc = "0";
    piet::SessionState s;
    explicit Fit(const std::string& wd) : s(wd) {}
    // e(name) as a do-file reads it (some e() scalars resolve from the fit's reply).
    double S(const char* n) {
      return piet::evalScalarExpr(std::string("e(") + n + ")", s).value_or(std::nan(""));
    }
    std::string M(const char* n) {
      const std::string* v = s.eval.eStrings.find(n);
      return v ? *v : std::string("<absent>");
    }
    const piet::eval::EvalMatrix* E(const char* n) {
      for (const auto& kv : s.eval.eMatrices)
        if (kv.first == n) return &kv.second;
      return nullptr;
    }
    double X(const char* n, size_t r, size_t c) {
      const auto* m = E(n);
      return m && r < m->data.size() && c < m->data[r].size() ? m->data[r][c] : std::nan("");
    }
    const piet::eval::EvalMatrix* R(const char* n) {
      for (const auto& kv : s.eval.rMatrices)
        if (kv.first == n) return &kv.second;
      return nullptr;
    }
  };
  // The cells' setup: auto.dta, w = 1 + mod(_n,3), cl = 1 + mod(_n,10).
  auto fit = [&](const std::string& line) {
    auto f = std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", f->s);
    (void)piet::dispatch("gen w = 1 + mod(_n,3)", f->s);
    (void)piet::dispatch("gen cl = 1 + mod(_n,10)", f->s);
    for (const auto& b : piet::dispatch(line, f->s))
      if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    return f;
  };
  auto near = [](double got, double want, double rtol) {
    return std::isfinite(got) && std::fabs(got - want) <= rtol * std::fabs(want);
  };
  const std::string kTobit = "ivtobit mpg trunk (weight = length displacement)";
  const std::string kProbit = "ivprobit foreign mpg (weight = length displacement)";

  {  // 7535132d31314526: ivtobit, ll(17)
    auto f = fit(kTobit + ", ll(17)");
    check(f->rc == "0" && f->S("ic") == 3 && f->S("converged") == 1 && f->S("rc") == 0,
          "ivtobit (7535132d): rc 0, e(ic) 3, e(converged) 1, e(rc) 0");
    check(near(f->X("ilog", 0, 0), -661.412993255242, 1e-10) && f->E("ilog") != nullptr &&
              f->E("ilog")->data[0].size() == 20 && near(f->S("ll"), -661.2662891749271, 1e-12),
          "ivtobit (7535132d): e(ilog) 1 x 20 from Stata's start (-661.412993255242), e(ll)");
    check(near(f->X("Sigma", 0, 0), 14.560097808774675, 1e-8) && near(f->S("chi2_exog"), 0.2939329848792948, 1e-7),
          "ivtobit (7535132d): e(Sigma)[1,1] = sd(e.mpg)^2, e(chi2_exog) the athrho ratio");
    check(f->S("N_lc") == 18 && f->S("N_unc") == 56 && f->S("N_rc") == 0 && f->S("llopt") == 17 &&
              f->S("ulopt") == 42 && f->S("tobitul") == 42 && f->M("limit_l") == "17" &&
              f->M("limit_u") == "+inf",
          "ivtobit (7535132d): counts, e(llopt) 17, e(ulopt) = e(tobitul) = max(mpg)+1 = 42, limits");
    check(f->S("k") == 10 && f->S("rank") == 10 && f->S("k_eq") == 5 && f->S("k_dv") == 2 &&
              f->S("endog_ct") == 1 && f->S("k_autoCns") == 0,
          "ivtobit (7535132d): e(k) e(rank) e(k_eq) e(k_dv) e(endog_ct) e(k_autoCns)");
    check(f->M("covariates") == "weight trunk" && f->M("exogvars") == "trunk" &&
              f->M("insts") == "trunk length displacement" && f->M("instd") == "weight" &&
              f->M("depvar") == "mpg weight" && f->M("user") == "ivtobit_eval()" &&
              f->M("vce") == "oim" &&
              f->M("diparm1") ==
                  "athrho2_1, label(\"corr(e.weight,e.mpg)\") function(tanh(@)) derivative(1/cosh(@)^2)" &&
              f->M("diparm3") == "lnsigma2, label(\"sd(e.weight)\") function(exp(@)) derivative(exp(@))",
          "ivtobit (7535132d): the variable lists, e(user), e(vce) oim, the diparm() transforms");
    const auto* t = f->R("table");
    check(t != nullptr && t->colnames.size() == 13 && t->colnames[10] == "_diparm1:corr(e.weight,e.mpg)" &&
              near(t->data[1][10], 0.12973860543343066, 1e-8),
          "ivtobit (7535132d): r(table) 9 x 13, the corr column's se by the delta method");
    check(f->s.eval.rStrings.find("label11") == nullptr,
          "ivtobit (7535132d): no r(label#) on a _diparm1 column");
  }
  {  // 23360a328113cf55: `if price > 4000`, the start from the unrestricted reduced form
    auto f = fit(kTobit + " if price > 4000, ll(17)");
    check(f->rc == "0" && near(f->X("ilog", 0, 0), -558.7423349775962, 1e-10) && f->S("ic") == 3,
          "ivtobit if (23360a32): e(ilog)[1,1] -558.74233 (Stata's start: reduced form over all rows)");
    check(near(f->X("b", 0, 0), -0.006297074840250194, 1e-9) && near(f->S("chi2"), 68.78676986840506, 1e-9),
          "ivtobit if (23360a32): e(b)[1,1] and e(chi2) at Stata's converged iterate");
  }
  {  // 3b360d83bd53ebfc: i.foreign, the base level in both equations and e(Cns)
    auto f = fit("ivtobit mpg i.foreign (weight = length displacement), ll(17)");
    const auto* b = f->E("b");
    check(f->rc == "0" && b != nullptr && b->colnames.size() == 12 && b->colnames[1] == "mpg:0b.foreign" &&
              b->colnames[4] == "weight:0b.foreign" && f->S("k_autoCns") == 2 && f->S("rank") == 10,
          "ivtobit i.foreign (3b360d83): e(b) carries 0b.foreign in both equations, k_autoCns 2, rank 10");
    const auto* cns = f->E("Cns");
    check(cns != nullptr && cns->data.size() == 2 && cns->colnames.size() == 13 &&
              cns->data[0][1] == 1 && cns->data[1][4] == 1,
          "ivtobit i.foreign (3b360d83): e(Cns) 2 x 13, one row per base column");
    check(f->M("covariates") == "weight 0b.foreign 1.foreign" && f->M("exogvars") == "foreign",
          "ivtobit i.foreign (3b360d83): e(covariates) and e(exogvars)");
  }
  {  // b88f9e5e09a15b94: bare ll, the outcome's minimum
    auto f = fit(kTobit + ", ll");
    check(f->rc == "0" && f->S("llopt") == 12 && f->M("limit_l") == "12" && f->S("N_lc") == 2 &&
              near(f->S("ll"), -688.8441645533931, 1e-9),
          "ivtobit, ll (b88f9e5e): censored at min(mpg) 12, e(N_lc) 2, e(ll)");
  }
  {  // 991ddaf9c04d3f24: ivtobit's two-step estimator
    auto f = fit(kTobit + ", ll(17) twostep");
    check(f->rc == "0" && f->M("method") == "twostep" && f->M("vce") == "twostep" &&
              near(f->X("b", 0, 0), -0.0064776865874229626, 1e-7) && near(f->S("chi2"), 97.98058048532167, 1e-7) &&
              near(f->S("chi2_exog"), 0.2935117969579968, 1e-7) && f->S("N_unc") == 56 && f->S("rank") == 3,
          "ivtobit twostep (991ddaf9): Newey's estimator with tobit steps, e(b), e(chi2), e(chi2_exog)");
  }
  {  // b8ad8db9a3de7be9: ivprobit
    auto f = fit(kProbit);
    check(f->rc == "0" && near(f->S("ll"), -520.227505926776, 1e-12) && f->S("ic") == 3 &&
              near(f->X("Sigma", 0, 1), 85.26022899710172, 1e-8) && f->X("Sigma", 0, 0) == 1,
          "ivprobit (b8ad8db9): e(ll), e(ic) 3, e(Sigma) with the structural variance 1");
    const auto* rules = f->E("rules");
    check(rules != nullptr && rules->data.size() == 1 && rules->data[0][0] == 0 && f->S("N_cds") == 0 &&
              f->S("k_eq") == 4 && f->M("user") == "ivfprobit_eval()" &&
              f->M("marginsok") ==
                  "asf fixedasf Pr XB default STRuctural fix(passthru) base(passthru) TARGet(passthru)",
          "ivprobit (b8ad8db9): e(rules) 1 x 4 zero, e(N_cds), e(k_eq) 4, e(user), e(marginsok)");
  }
  {  // 3972aaf8547a8ee9: i.rep78, levels taken out by the perfect-prediction screen
    auto f = fit("ivprobit foreign i.rep78 (weight = length displacement)");
    const auto* rules = f->E("rules");
    check(f->rc == "0" && rules != nullptr && rules->data.size() == 3 && rules->rownames[2] == "5.rep78" &&
              rules->data[2][0] == 4 && rules->data[1][3] == 8 && f->S("rank") == 11,
          "ivprobit i.rep78 (3972aaf8): e(rules) 1b.rep78 / 2.rep78 / 5.rep78 (collinear, op 4), rank 11");
    check(f->M("covariates") == "weight 3b.rep78 4.rep78 5.rep78",
          "ivprobit i.rep78 (3972aaf8): e(covariates) over the screened sample, base moved to 3");
  }
  {  // b4f0a6f73c3adcb9: ivprobit's two-step estimator
    auto f = fit(kProbit + ", twostep");
    const auto* rules = f->E("rules");
    check(f->rc == "0" && rules != nullptr && rules->data.size() == 2 && f->M("covariates") == "weight mpg" &&
              f->M("footnote") == "ivprobit_footnote" && f->R("table") != nullptr,
          "ivprobit twostep (b4f0a6f7): e(rules) 2 x 4, e(covariates), e(footnote), r(table)");
  }
  {  // 3cebabefdf7720a5: iterate(2)
    auto f = fit(kProbit + ", iterate(2)");
    check(f->rc == "0" && f->S("ic") == 2 && f->S("converged") == 0 && f->S("rc") == 0 &&
              near(f->X("b", 0, 2), 9.97391418659813, 1e-8) && near(f->X("ilog", 0, 2), -520.2275059669522, 1e-11),
          "ivprobit iterate(2) (3cebabef): rc 0 at iterate 2, e(converged) 0, Stata's e(b) there");
  }
  {  // af860fcd / 6b5fe0d1 / 13e8faa5: [fweight=w] [iweight=w] [pweight=w], one likelihood
    auto fw = fit(kProbit + " [fweight=w]");
    auto iw = fit(kProbit + " [iweight=w]");
    auto pw = fit(kProbit + " [pweight=w]");
    check(fw->rc == "0" && iw->rc == "0" && pw->rc == "0" && fw->S("N") == 149 && iw->S("N") == 74 &&
              pw->S("N") == 74,
          "ivprobit weights (af860fcd/6b5fe0d1/13e8faa5): rc 0, e(N) Sum w 149 under fw, 74 under iw/pw");
    check(near(fw->X("ilog", 0, 0), -1041.9097674273114, 1e-10) && near(iw->X("ilog", 0, 0), -1041.9097674273114, 1e-10) &&
              near(fw->S("ll"), -1041.469426059755, 1e-10) && near(fw->X("b", 0, 0), -0.00269461857906937, 1e-8),
          "ivprobit weights: the weighted start and likelihood (e(ilog)[1,1], e(ll), e(b)[1,1] as Stata's)");
    check(pw->M("vce") == "robust" && pw->M("crittype") == "log pseudolikelihood",
          "ivprobit [pweight=] (13e8faa5): e(vce) robust, e(crittype) log pseudolikelihood");
    auto tf = fit(kTobit + " [fweight=w], ll(17)");
    check(tf->rc == "0" && tf->S("N") == 149 && tf->S("N_lc") == 38 &&
              near(tf->S("ll"), -1327.3943825668982, 1e-10) && near(tf->X("ilog", 0, 0), -1327.72094349881, 1e-10),
          "ivtobit [fweight=] (0795a0bf): e(N) 149, e(N_lc) 38 counted w times, e(ll), e(ilog)[1,1]");
  }
  {  // twostep [fweight=] (rule, no bank cell): ivprobit.ado / ivtobit.ado's TwoStep
     // pass the fweight to every first-stage regression, both probit / tobit steps and
     // the regression that completes Omega, and e(N) is Sum w; the answer is the
     // expanded data's. Other weights stay r(498) before estimating.
    const auto then = [](Fit& f, const std::string& line) {
      for (const auto& b : piet::dispatch(line, f.s))
        if (b.is_object() && b.value("type", std::string()) == "error") f.rc = piet::eval::coarseRc(b);
    };
    auto pf = fit(kProbit + " [fweight=w], twostep");
    auto pe = fit("expand w");
    then(*pe, kProbit + ", twostep");
    check(pf->rc == "0" && pe->rc == "0" && pf->S("N") == 149 && pe->S("N") == 149 &&
              pf->M("wtype") == "fweight" && near(pf->X("b", 0, 0), pe->X("b", 0, 0), 1e-9) &&
              near(pf->X("V", 0, 0), pe->X("V", 0, 0), 1e-9) && near(pf->X("V", 1, 1), pe->X("V", 1, 1), 1e-9) &&
              near(pf->S("chi2"), pe->S("chi2"), 1e-9) && near(pf->S("chi2_exog"), pe->S("chi2_exog"), 1e-9),
          "ivprobit twostep [fweight=]: e(N) 149, e(b), e(V), e(chi2), e(chi2_exog) = the expanded data's");
    auto tf = fit(kTobit + " [fweight=w], ll(17) twostep");
    auto te = fit("expand w");
    then(*te, kTobit + ", ll(17) twostep");
    check(tf->rc == "0" && te->rc == "0" && tf->S("N") == 149 && tf->S("N_lc") == 38 && tf->S("N_unc") == 111 &&
              te->S("N_lc") == 38 && near(tf->X("b", 0, 0), te->X("b", 0, 0), 1e-9) &&
              near(tf->X("V", 0, 0), te->X("V", 0, 0), 1e-9) && near(tf->S("chi2"), te->S("chi2"), 1e-9),
          "ivtobit twostep [fweight=]: e(N) 149, e(N_lc) 38 counted w times, e(b), e(V) = the expanded data's");
    auto iw = fit(kProbit + " [iweight=w], twostep");
    check(iw->rc == "498", "ivprobit twostep [iweight=]: r(498), only fweights. Got " + iw->rc);
  }
  {  // 3472f041e668a17e: `in 1/60`
    auto f = fit(kProbit + " in 1/60");
    check(f->rc == "0" && f->S("N") == 60, "ivprobit in 1/60 (3472f041): rc 0 on 60 rows. Got " + f->rc);
  }
  {  // 5ca1f476479081d7: bysort foreign: the last group's fit, e(cmdline) as typed
    auto f = fit("bysort foreign: " + kTobit + ", ll(17)");
    check(f->rc == "0" && f->M("cmdline") == "ivtobit mpg trunk (weight = length displacement), ll(17)",
          "bysort foreign: ivtobit (5ca1f476): e(cmdline) without the group range. Got " + f->M("cmdline"));
  }
  {  // by goes past a group that ends r(2000) and stops at any other code (rule from
     // vs-stata bank 2eb95e73 / 808b5d9c: groups rep78 1 and 2 r(2000), the loop goes on;
     // 57ce38f7: a last group r(2000) leaves rc 0). The generic by driver, through ttest.
    auto f = fit("bysort rep78: ttest mpg == 20 if foreign == 1 & rep78 < .");
    int headers = 0, notes = 0;
    for (const auto& b : piet::dispatch("bysort rep78: ttest mpg == 20 if foreign == 1 & rep78 < .", f->s)) {
      if (!b.is_object() || b.value("type", std::string()) != "display") continue;
      const std::string t = b.value("text", std::string());
      if (t.rfind("-> rep78 = ", 0) == 0) ++headers;
      if (t.find("no observations") != std::string::npos) ++notes;
    }
    check(f->rc == "0" && headers == 6 && notes == 3,
          "bysort: a group ending r(2000) prints its message and the loop goes on (6 headers, 3 notes, rc 0). Got rc " +
              f->rc + ", " + std::to_string(headers) + " headers, " + std::to_string(notes) + " notes");
    auto g = fit("bysort foreign: ttest zzz == 0");
    check(g->rc == "111", "bysort: any other code still stops the loop with that code. Got " + g->rc);
  }
  {  // 2eb95e73fad87cdf: `bysort rep78: ivprobit foreign mpg (weight = length displacement)`.
     // Groups 1 and 2 end r(2000) and the loop goes on; group 5's outcome is separated, the
     // likelihood has no maximum, Stata calls all 301 iterates non-concave, posts the fit
     // (e(converged) 0, e(ic) 300, e(rc) 430, e(rank) 5, e(chi2) . with e(df_m) 0, no
     // e(cmdline)) and ends r(430); the loop never reaches rep78 == . .
    auto cell = fit("bysort rep78: " + kProbit);
    int headers = 0;
    bool missingGroup = false;
    for (const auto& b : piet::dispatch("bysort rep78: " + kProbit, cell->s)) {
      if (!b.is_object() || b.value("type", std::string()) != "display") continue;
      const std::string t = b.value("text", std::string());
      if (t.rfind("-> rep78 = ", 0) == 0) ++headers;
      if (t == "-> rep78 = .") missingGroup = true;
    }
    check(cell->rc == "430" && headers == 5 && !missingGroup && cell->S("ic") == 300 && cell->S("N") == 11,
          "bysort rep78: ivprobit (2eb95e73): groups 1-5 in order, r(430) from group 5 (11 obs, 300 iterations). "
          "Got rc " + cell->rc + ", " + std::to_string(headers) + " headers");
    auto g5 = fit(kProbit + " if rep78 == 5");
    check(g5->rc == "430" && g5->S("converged") == 0 && g5->S("ic") == 300 && g5->S("rc") == 430 &&
              std::fabs(g5->S("ll") + 63.31335816561885) < 1e-12 && g5->S("rank") == 5,
          "ivprobit, rep78 == 5 (2eb95e73): not converged at 300, e(rc) 430, e(ll) Stata's, e(rank) 5");
    check(std::isnan(g5->S("chi2")) && g5->S("df_m") == 0 && std::isnan(g5->S("chi2_exog")) &&
              g5->X("V", 2, 2) == 0 && g5->X("V", 7, 7) == 0 && g5->M("cmdline") == "<absent>",
          "ivprobit, rep78 == 5 (2eb95e73): e(chi2) ., e(df_m) 0, e(chi2_exog) ., dropped parameters' "
          "variance 0, no e(cmdline) at all (not even an empty one). Got cmdline `" + g5->M("cmdline") + "`");
    // The table it posts for r(table): the dropped parameters marked se_missing, the corr
    // transform with no se or interval (what Stata's r(table) 9 x 11 shows as missing).
    bool diparmReady = false, colsReady = false;
    if (g5->s.lastEstBlock.has_value()) {
      const auto& blk = *g5->s.lastEstBlock;
      auto dp = blk.value("rtable_diparm", nlohmann::ordered_json::array());
      diparmReady = dp.size() == 2 && dp[0].value("b", 0.0) < -0.999 && dp[0]["se"].is_null() &&
                    dp[1]["se"].is_number();
      auto rc = blk.value("rtable_cols", nlohmann::ordered_json::array());
      colsReady = rc.size() == 9 && rc[0].value("se_missing", false) && rc[7].value("se_missing", false);
    }
    check(diparmReady && colsReady,
          "ivprobit, rep78 == 5 (2eb95e73): the block carries r(table)'s columns, dropped ones se_missing, "
          "and the corr transform with a missing se");
    // The estimation block says the line ends r(430): the console draws "convergence not
    // achieved" above the table and no warning under it.
    {
      auto h = std::make_unique<Fit>(workdir);
      (void)piet::dispatch("use \"" + autoDta + "\", clear", h->s);
      int rc430Blocks = 0;
      for (const auto& b : piet::dispatch("capture noisily " + kProbit + " if rep78 == 5", h->s))
        if (b.is_object() && b.value("type", std::string()) == "estimation" && b.value("converged", true) == false &&
            b.value("rc", 0) == 430)
          ++rc430Blocks;
      check(rc430Blocks == 1, "ivprobit, rep78 == 5 (2eb95e73): the posted block is converged false with rc 430");
    }
    auto g5i = fit(kProbit + " if rep78 == 5, iterate(5)");
    check(g5i->rc == "0" && g5i->S("converged") == 0 && g5i->S("ic") == 5 && g5i->S("rc") == 0,
          "ivprobit, rep78 == 5, iterate(5): the fit posted, rc 0, e(converged) 0, e(ic) 5. Got " + g5i->rc);
  }
  {  // A fit stopped on a non-concave start (Stata, CR-IVML ivml_probe2.log `ivprobit yb x
     // (xe = z2) if d==0, iterate(0)` on the BUG-1169 data): "(not concave)", the table
     // posted with xe's se, z, p and interval missing, x and _cons se 1.61e+09, corr se
     // 206.3308, sd se .018432, Wald chi2(1) on the one testable slope, rc 0.
    auto f = std::make_unique<Fit>(workdir);
    for (const char* line :
         {"clear", "set obs 200", "generate x = mod(_n*7,23)/4 - 2.75 + mod(_n,3)/8",
          "generate eps = (mod(_n*37,41)/41 + mod(_n*53,59)/59 + mod(_n*29,31)/31 - 1.5)*2.2",
          "generate d = mod(_n,9)==0", "generate z2 = mod(_n*13,29)/7 - 2", "generate xe = 0.5*z2 + 0.3*x + eps/3",
          "generate yb = ((0.5*x + 0.3*xe + eps) > 0) | d", "ivprobit yb x (xe = z2) if d==0, iterate(0)"})
      for (const auto& b : piet::dispatch(line, f->s))
        if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    const auto* t = f->R("table");
    check(f->rc == "0" && f->S("converged") == 0 && f->S("ic") == 0 &&
              std::fabs(f->S("ll") + 61.553960978334324) < 1e-12 && f->S("rank") == 7 && f->X("V", 0, 0) == 0 &&
              near(std::sqrt(f->X("V", 1, 1)), 1.61e9, 5e-3) && f->S("df_m") == 1,
          "ivprobit iterate(0), non-concave start: rc 0, e(ll), e(rank) 7, se(xe) dropped, se(x) 1.61e+09, chi2(1)");
    check(t != nullptr && t->colnames.size() == 10 && std::isnan(t->data[1][0]) &&
              near(t->data[1][8], 206.3308, 3e-7) && near(t->data[1][9], .018432, 3e-5),
          "ivprobit iterate(0), non-concave start: r(table) se(xe) ., corr se 206.3308, sd se .018432");
  }
  // A run of lines on auto.dta, each line's error code kept in rc (the last one wins);
  // every block returned is kept for inspection.
  auto run = [&](const std::vector<std::string>& lines, nlohmann::ordered_json* blocks = nullptr) {
    auto f = std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", f->s);
    for (const auto& line : lines) {
      f->rc = "0";
      for (const auto& b : piet::dispatch(line, f->s)) {
        if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
        if (blocks != nullptr) blocks->push_back(b);
      }
    }
    return f;
  };
  const auto colOf = [](const piet::eval::EvalMatrix* m, const std::string& name) -> long {
    if (m == nullptr) return -1;
    for (size_t j = 0; j < m->colnames.size(); ++j)
      if (m->colnames[j] == name) return static_cast<long>(j);
    return -1;
  };
  {  // 2eb95e73fad87cdf, groups rep78 1 and 2: Stata prints "outcome does not vary; remember:"
     // with its two indented lines, then r(2000)'s "no observations", and the loop goes on.
     // A loop whose LAST group ends r(2000) leaves no group's fit behind: e() empty but for
     // e(cmdline) as typed (57ce38f7 `bysort rep78: probit`, ec4f8dfb `logit`; ivprobit is
     // taken to end the same way). Here group g == 2 holds rep78 1 and 2 (all foreign 0).
    const std::string kNoVary =
        "outcome does not vary; remember:\n                                  0 = negative outcome,\n"
        "        all other nonmissing values = positive outcome\nno observations";
    nlohmann::ordered_json blocks = nlohmann::ordered_json::array();
    auto a = run({"keep if rep78==4 | rep78<=2", "generate g = cond(rep78==4, 1, 2)", "bysort g: " + kProbit},
                 &blocks);
    int notes = 0;
    for (const auto& b : blocks)
      if (b.is_object() && b.value("type", std::string()) == "display" && b.value("text", std::string()) == kNoVary)
        ++notes;
    check(a->rc == "0" && notes == 1 && a->M("cmd") == "<absent>" && a->s.eval.eScalars.find("N") == nullptr &&
              a->E("b") == nullptr && a->M("cmdline") == kProbit,
          "bysort: ivprobit whose last group ends r(2000): Stata's message, rc 0, e() empty but for e(cmdline). "
          "Got rc " + a->rc + ", " + std::to_string(notes) + " notes, e(cmd) `" + a->M("cmd") + "`, cmdline `" +
              a->M("cmdline") + "`");
    auto b = run({"keep if rep78==4 | rep78<=2", "generate g = cond(rep78==4, 2, 1)", "bysort g: " + kProbit});
    check(b->rc == "0" && b->M("cmd") == "ivprobit" && b->S("N") == 18 && b->M("cmdline") == kProbit,
          "bysort: ivprobit whose first group ends r(2000) and last fits: the last group's fit (e(N) 18)");
    auto c = run({"keep if rep78==4 | rep78<=2", "generate g = cond(rep78==4, 1, 2)",
                  "bysort g: ivtobit mpg weight (length = displacement) if rep78==4, ll(15)"});
    check(c->rc == "0" && c->M("cmd") == "<absent>" &&
              c->M("cmdline") == "ivtobit mpg weight (length = displacement) if rep78==4, ll(15)",
          "bysort: ivtobit whose last group has no observations: e() empty but for e(cmdline)");
  }
  {  // review 2 F4: a regressor collinear with the others is removed before the fit, as
     // Stata's _rmcoll does it (the earlier one kept): "note: mpg2 omitted because of
     // collinearity.", `o.mpg2` held at 0 in both equations, e(rules) row mpg2 (4, 0, 0, 0),
     // and the fit of the model without it (bank 3972aaf8 shows the same for a factor
     // level, 5o.rep78 in both equations). Before, the singular column went to the fit
     // and ran 300 iterations to r(430).
    nlohmann::ordered_json blocks = nlohmann::ordered_json::array();
    auto plain = run({kProbit});
    auto f = run({"generate mpg2 = 2*mpg", "ivprobit foreign mpg mpg2 (weight = length displacement)"}, &blocks);
    bool noted = false;
    for (const auto& b : blocks)
      if (b.is_object() && b.value("type", std::string()) == "estimation")
        for (const auto& w : b.value("warnings", nlohmann::ordered_json::array()))
          if (w.is_string() && w.get<std::string>() == "mpg2 omitted because of collinearity.") noted = true;
    const auto* eb = f->E("b");
    const auto* rules = f->E("rules");
    check(f->rc == "0" && f->S("converged") == 1 && near(f->S("ll"), plain->S("ll"), 1e-12) && noted &&
              colOf(eb, "foreign:o.mpg2") == 2 && colOf(eb, "weight:o.mpg2") == 5 && f->X("b", 0, 2) == 0 &&
              rules != nullptr && rules->rownames.size() == 1 && rules->rownames[0] == "mpg2" &&
              rules->data[0][0] == 4,
          "ivprobit with mpg2 = 2*mpg: rc 0, converged, the fit without mpg2, o.mpg2 in both equations, "
          "e(rules) mpg2 4, the note. Got rc " + f->rc + ", ll " + std::to_string(f->S("ll")));
    // An instrument collinear with another: `_rmcoll inst exog, expand` omits the later one.
    auto z = run({"generate l2 = 3*length", "ivprobit foreign mpg (weight = length l2 displacement)"});
    check(z->rc == "0" && near(z->S("ll"), plain->S("ll"), 1e-12) && z->M("insts") == "mpg length o.l2 displacement",
          "ivprobit with a collinear instrument: o.l2 in the reduced form, the same fit. Got " + z->M("insts"));
    // An endogenous regressor collinear with an exogenous one: r(498).
    auto e = run({"generate w2 = weight", "ivprobit foreign weight (w2 = length)"});
    check(e->rc == "498", "ivprobit, endogenous regressor collinear: r(498). Got " + e->rc);
    // ivtobit (ivrmcollin): the endogenous regressors first, then the exogenous ones; the
    // instruments among themselves (`o.`), then an instrument the regressors span leaves the list.
    auto tp = run({"ivtobit mpg weight (length = displacement), ll(17)"});
    auto t1 = run({"generate w3 = 2*weight", "ivtobit mpg weight w3 (length = displacement), ll(17)"});
    check(t1->rc == "0" && near(t1->S("ll"), tp->S("ll"), 1e-12) && colOf(t1->E("b"), "mpg:o.w3") == 2 &&
              colOf(t1->E("b"), "length:o.w3") == 5,
          "ivtobit with w3 = 2*weight: o.w3 in both equations, the fit without it");
    auto t2 = run({"generate d2 = 2*displacement", "ivtobit mpg weight (length = displacement d2), ll(17)"});
    check(t2->rc == "0" && near(t2->S("ll"), tp->S("ll"), 1e-12) && t2->M("insts") == "weight displacement o.d2",
          "ivtobit with a collinear instrument: o.d2. Got " + t2->M("insts"));
    auto t3 = run({"generate w2 = weight", "ivtobit mpg weight (length = displacement w2), ll(17)"});
    check(t3->rc == "0" && near(t3->S("ll"), tp->S("ll"), 1e-12) && t3->M("insts") == "weight displacement",
          "ivtobit with an instrument equal to a regressor: dropped from the list. Got " + t3->M("insts"));
  }
  {  // 9b809a65e59006ef nolog, 58e5a2c89b7780b9 first: accepted
    auto f = fit(kProbit + ", nolog");
    check(f->rc == "0", "ivprobit nolog (9b809a65): accepted, rc 0. Got " + f->rc);
    auto g = fit(kProbit + ", first");
    check(g->rc == "0", "ivprobit first (58e5a2c8): accepted, rc 0. Got " + g->rc);
  }
  fs::remove_all(workdir, ec);
}
