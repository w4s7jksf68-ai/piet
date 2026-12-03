// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// m15 S2a -- selftest arms for `ivregress` and `ivreg`
// (estimation/instrumental_variables.cpp), on tests/validate/auto.hbin (Stata's
// auto.dta).
//
// Oracle: the PIET-vs-Stata truth bank (StataBE 19.5, 2026-11-10); each arm names
// its cell. 2SLS is closed form, so its numbers are pinned at the T2 tier of
// tests/eval/TOLERANCE.md (1e-9 relative; a matrix against its largest element).
#include "selftest_feature_cases.h"
#include "selftest_support.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "io/win_compat.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/macros.h"  // evalArith: e() scalars read from the fit
#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace {

using ojson = nlohmann::ordered_json;
namespace fs = std::filesystem;

// rc of the first error block of a dispatched line ("0" when none).
std::string rcOf(const std::string& cmd, piet::SessionState& s) {
  try {
    const ojson blocks = piet::dispatch(cmd, s);
    if (blocks.is_array())
      for (const auto& b : blocks)
        if (b.is_object() && b.value("type", std::string()) == "error")
          return piet::eval::coarseRc(b) + " " + b.value("message", std::string());
  } catch (const std::exception& e) {
    return std::string("threw ") + e.what();
  }
  return "0";
}

std::string g17(double v) {
  char b[64];
  std::snprintf(b, sizeof b, "%.17g", v);
  return b;
}

// Every element of e(name) against `want` (row-major), each within rtol of the
// largest |want| element. "" when they agree.
std::string matrixClose(piet::SessionState& s, const char* name, size_t rows,
                        const std::vector<double>& want, double rtol) {
  const auto m = s.eval.resolveEMatrix(name);
  if (!m) return std::string("e(") + name + ") absent";
  double scale = 0;
  for (double w : want) scale = std::fmax(scale, std::fabs(w));
  const size_t cols = want.size() / rows;
  for (size_t i = 0; i < rows; ++i)
    for (size_t j = 0; j < cols; ++j) {
      const double w = want[i * cols + j];
      const double g = i < m->data.size() && j < m->data[i].size() ? m->data[i][j] : std::nan("");
      if (!(std::fabs(g - w) <= rtol * scale))
        return std::string(name) + "[" + std::to_string(i + 1) + "," + std::to_string(j + 1) + "] " +
               g17(g) + " want " + g17(w);
    }
  return "";
}

std::string eStr(piet::SessionState& s, const char* name) {
  return s.eval.eStrings.get(name, std::string());
}

// An e() scalar: the posted value, else what `e(name)` evaluates to (a scalar read
// from the fit's reply), NaN when missing.
double eNum(piet::SessionState& s, const char* name) {
  if (const double* p = s.eval.eScalars.find(name)) return *p;
  const auto v = piet::eval::evalArith(std::string("e(") + name + ")", &s.eval);
  try {
    return v.has_value() ? std::stod(*v) : std::nan("");
  } catch (const std::exception&) {
    return std::nan("");
  }
}

bool rel(double got, double want, double rtol) {
  return std::fabs(got - want) <= rtol * std::fabs(want);
}

}  // namespace

void testM15S2aIvregress() {
  std::printf("[selftest] --- m15 S2a: ivregress / ivreg against the truth bank ---\n");
  const std::string autoFix = selftestValidateDir() + "/auto.hbin";
  if (!std::ifstream(cecon::to_native_path(autoFix)).good()) {
    w2skip("m15 S2a ivregress arms (need tests/validate/auto.hbin)", "fixture not found at " + autoFix);
    return;
  }
  std::error_code ec;
  const std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15_s2a_iv").u8string();
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);

  // S2a-1 (bank 0b7a672b20aeb4a9): ivregress's absorb() projects rep78 out of every
  // variable and adds the means back, so the fit keeps _cons; e(rank) 3, e(df_m) 2,
  // e(tss) the projected depvar's centred sum of squares and e(mss) = tss - rss < 0,
  // and the 1 x 1 bookkeeping matrices. The pre-S2a build had no _cons (e(b) refused).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    const std::string line = "ivregress 2sls price weight (mpg = length turn), absorb(rep78)";
    const std::string rc = rcOf(line, s);
    const std::string v =
        rc == "0" ? matrixClose(s, "V", 3,
                                {384118.050442094, 2113.8158799610637, -14586968.642696954,
                                 2113.8158799610637, 12.166465030881307, -81891.90835903592,
                                 -14586968.642696954, -81891.90835903592, 559114416.414639},
                                1e-9)
                  : "rc " + rc;
    w2check(v.empty(), "m15 S2a-1: `" + line + "` is rc 0 and e(V) (mpg weight _cons) is Stata's "
                       "(bank 0b7a672b, T2). " + v);
    const std::string b = rc == "0" ? matrixClose(s, "b", 1, {1007.04045193305, 7.98207292195181,
                                                             -39495.5782593013},
                                                  1e-9)
                                    : "rc " + rc;
    w2check(b.empty(), "m15 S2a-1: e(b) carries _cons -39495.58 (bank 0b7a672b). " + b);
    w2check(eNum(s, "rank") == 3 && eNum(s, "df_m") == 2 && eNum(s, "df_a") == 4 &&
                eNum(s, "k_absorb") == 5 && rel(eNum(s, "tss"), 568436416.2416667, 1e-9) &&
                rel(eNum(s, "rss"), 1244183759.9120216, 1e-9) &&
                rel(eNum(s, "mss"), -675747343.670355, 1e-9) && eNum(s, "adjdf") == 0 &&
                eNum(s, "converged") == 1 && eNum(s, "map_iterate") == 50 &&
                eNum(s, "map_tolerance") == 1e-8,
            "m15 S2a-1: e(rank) 3, e(df_m) 2, e(df_a) 4, e(k_absorb) 5, e(tss)/e(rss)/e(mss) "
            "568436416.24/1244183759.91/-675747343.67, e(adjdf) 0, e(converged) 1, "
            "e(map_iterate) 50, e(map_tolerance) 1e-8. Got rank " + g17(eNum(s, "rank")) + " mss " +
                g17(eNum(s, "mss")));
    w2check(eStr(s, "apm") == "projection" && eStr(s, "map_method") == "projection" &&
                eStr(s, "map_log") == "0" &&
                eStr(s, "datasignaturevars") == "price mpg weight length turn rep78" &&
                eStr(s, "absvar") == "rep78",
            "m15 S2a-1: e(apm) = e(map_method) projection, e(map_log) 0, e(datasignaturevars) "
            "\"price mpg weight length turn rep78\". Got `" + eStr(s, "datasignaturevars") + "`");
    const std::string k = matrixClose(s, "kabsorb", 1, {5}, 0) + matrixClose(s, "dfabsorb", 1, {4}, 0) +
                          matrixClose(s, "ksingle", 1, {0}, 0);
    w2check(k.empty(), "m15 S2a-1: e(kabsorb) 5, e(dfabsorb) 4, e(ksingle) 0. " + k);
  }

  // S2a-2 (bank a9d50251c3f48378): two-step gmm posts e(J) with the step-1 weight
  // matrix, e(W) = N (sum e1^2 z z')^-1 and e(S) = sum e^2 z z' at the final
  // residuals, on `weight _cons length turn`. (e(b) and the sums of squares differ from
  // the bank by ~2e-9: Stata's own rounding, against an exact rational computation
  // that this fit meets to ~1e-11; e(J) and e(W) are compared at 1e-9 here.)
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    const std::string rc = rcOf("ivregress gmm price weight (mpg=length turn)", s);
    const auto W = s.eval.resolveEMatrix("W");
    const auto S = s.eval.resolveEMatrix("S");
    const bool names = W && S && W->colnames == std::vector<std::string>{"weight", "_cons", "length", "turn"} &&
                       S->rownames == W->colnames;
    w2check(rc == "0" && rel(eNum(s, "J"), 0.704841480000538, 1e-9) && names &&
                rel(W->data[0][0], 3.8223132912944e-13, 1e-9) &&
                rel(S->data[0][0], 1.8708658738032828e16, 1e-8),
            "m15 S2a-2: `ivregress gmm price weight (mpg=length turn)` posts e(J) .70484148, e(W) and "
            "e(S) on weight _cons length turn (bank a9d50251). Got rc " + rc + " J " + g17(eNum(s, "J")));
  }

  // S2a-3 (bank 447495d292968b9c): liml solved on centred residual vectors. The
  // pre-S2a raw cross-product form was 8e-10 off an exact rational computation in
  // e(b)[1,1] and 1.4e-9 off the bank in e(V); Stata's own e(b) is within 2e-10 of it.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    const std::string rc = rcOf("ivregress liml price weight (mpg=length turn)", s);
    const std::string b = rc == "0" ? matrixClose(s, "b", 1,
                                                  {1858.0061960991006, 13.208239912811223,
                                                   -73286.99852933735},
                                                  5e-10)
                                    : "rc " + rc;
    w2check(b.empty() && rel(eNum(s, "kappa"), 1.0067869523729984, 1e-12),
            "m15 S2a-3: `ivregress liml price weight (mpg=length turn)` e(b) and e(kappa) are "
            "Stata's (bank 447495d2). " + b);
  }

  // S2a-4 (bank ed138da9e74802c0): liml under vce(cluster) posts e(V_modelbased),
  // the unscaled k-class bread.
  const std::string nlsw = selftestValidateDir() + "/nlsw88.hbin";
  if (std::ifstream(cecon::to_native_path(nlsw)).good()) {
    piet::SessionState s(workdir);
    (void)rcOf("use " + nlsw + ", clear", s);
    const std::string rc =
        rcOf("ivregress liml wage ttl_exp (tenure = age hours), vce(cluster industry)", s);
    const auto vmb = s.eval.resolveEMatrix("V_modelbased");
    w2check(rc == "0" && vmb && vmb->data.size() == 3 &&
                rel(vmb->data[0][0], 0.026805096965722933, 1e-9) &&
                rel(vmb->data[2][2], 0.19847411718361063, 1e-9),
            "m15 S2a-4: liml vce(cluster industry) posts e(V_modelbased) [1,1] .0268051, [3,3] "
            ".1984741 (bank ed138da9). rc " + rc);
  } else {
    w2skip("m15 S2a-4 liml V_modelbased", "fixture not found at " + nlsw);
  }

  // S2a-5 (bank 5348cb593e6b7c29, 967dfc9a87636348): `first` keeps the stage in e()
  // as e(b_mpg) / e(V_mpg) with e(first) mpg; an `i.var` instrument is expanded in
  // e(exog) as fvexpand writes it.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg=length turn), first", s);
    const auto b = s.eval.resolveEMatrix("b_mpg");
    w2check(rc == "0" && eStr(s, "first") == "mpg" && b && b->colnames.size() == 4 &&
                b->colnames[0] == "mpg:weight" && b->colnames[3] == "mpg:_cons" &&
                rel(b->data[0][0], -0.003723224849678407, 1e-9) &&
                s.eval.resolveEMatrix("V_mpg").has_value(),
            "m15 S2a-5: `ivregress ..., first` posts e(first) mpg and e(b_mpg) [mpg:weight .. "
            "mpg:_cons] (bank 5348cb59). rc " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = i.rep78)", s);
    w2check(rc == "0" && eStr(s, "exog") == "weight 1b.rep78 2.rep78 3.rep78 4.rep78 5.rep78" &&
                eStr(s, "idtype") == "overidentified",
            "m15 S2a-5: e(exog) expands i.rep78 as `1b.rep78 2.rep78 ...`, idtype overidentified "
            "(bank 967dfc9a). Got `" + eStr(s, "exog") + "`");
  }

  // S2a-6 (bank bbd111147d216b28): a clustered V of rank 2 still gets Stata's model
  // chi2 -- `test` of the slopes on the columns a largest-pivot sweep keeps.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use \"" + selftestValidateDir() + "/dta_fixtures/fatalities_118.dta\", clear", s);
    (void)rcOf("egen sid = group(state)", s);
    (void)rcOf("gen double frate = fatal/pop*10000", s);
    const std::string rc =
        rcOf("ivregress 2sls frate unemp i.sid (beertax = spirits drinkage), vce(cluster sid)", s);
    w2check(rc == "0" && rel(eNum(s, "chi2"), 1.8725753082735537, 1e-8),
            "m15 S2a-6: e(chi2) 1.8725753 on the rank-2 cluster V (bank bbd11114). rc " + rc +
                " chi2 " + g17(eNum(s, "chi2")));
  }

  // S2a-7: forms the pre-S2a build refused. Bank 445c8b8e `ivregress 2sls price weight
  // mpg` (no paren block: OLS with ivregress's statistics, se[weight] .6282189,
  // e(exog) "weight mpg"); e45b3777 `perfect` (the plain fit); 49ba4131 `ivreg ...,
  // absorb(rep78)` r(101); a5b65296 `ivreg ..., f` the plain ivreg fit.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    std::string rc = rcOf("ivregress 2sls price weight mpg", s);
    const auto V = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && V && V->data.size() == 3 &&
                rel(std::sqrt(V->data[0][0]), 0.6282188733360003, 1e-8) &&
                eStr(s, "exog") == "weight mpg" && eNum(s, "k_endog") == 0,
            "m15 S2a-7: `ivregress 2sls price weight mpg` fits with se[weight] .6282189 and "
            "e(exog) `weight mpg` (bank 445c8b8e). rc " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), perfect", s);
    w2check(rc == "0" && rel(eNum(s, "chi2"), 7.58, 1e-3),
            "m15 S2a-7: `..., perfect` is rc 0 with the plain fit's chi2 7.58 (bank e45b3777). rc " + rc);
    rc = rcOf("ivregress liml price weight (mpg = length turn), perfect", s);
    w2check(rc.rfind("198", 0) == 0, "m15 S2a-7: liml refuses perfect, r(198). Got " + rc);
    rc = rcOf("ivreg price weight (mpg = length turn), absorb(rep78)", s);
    w2check(rc.rfind("101", 0) == 0,
            "m15 S2a-7: `ivreg ..., absorb(rep78)` is r(101) (bank 49ba4131). Got " + rc);
    rc = rcOf("ivreg price weight (mpg = length turn), f", s);
    w2check(rc == "0" && eStr(s, "cmd") == "ivreg",
            "m15 S2a-7: `ivreg ..., f` is the plain ivreg fit (bank a5b65296). rc " + rc);
  }

  // S2a-8: collinear variables are omitted, not refused. Bank 28996157 `(mpg=length l2
  // turn)`, l2 = 2*length: e(exog) `weight length o.l2 turn`; 18eb9e3d `weight
  // (x=length)`, x = weight+1: o.weight, e(df_m) 1; 58c1c0aa `in 1/4`: turn dropped,
  // e(exog) `weight length`, justidentified.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen l2 = 2*length", s);
    (void)rcOf("gen x = weight+1", s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg=length l2 turn)", s);
    w2check(rc == "0" && eStr(s, "exog") == "weight length o.l2 turn",
            "m15 S2a-8: l2 = 2*length is omitted as o.l2 (bank 28996157). rc " + rc + " exog `" +
                eStr(s, "exog") + "`");
    rc = rcOf("ivregress 2sls price weight (x=length)", s);
    w2check(rc == "0" && eNum(s, "df_m") == 1 && eStr(s, "exogr") == "o.weight",
            "m15 S2a-8: weight collinear with x is o.weight, e(df_m) 1 (bank 18eb9e3d). rc " + rc +
                " exogr `" + eStr(s, "exogr") + "`");
    rc = rcOf("ivregress 2sls price weight (mpg=length turn) in 1/4", s);
    w2check(rc == "0" && eStr(s, "exog") == "weight length" && eStr(s, "idtype") == "justidentified",
            "m15 S2a-8: `in 1/4` drops turn from the instruments (bank 58c1c0aa). rc " + rc +
                " exog `" + eStr(s, "exog") + "`");
  }

  // S2a-9: weights and `in`. Bank 0390dc6d `ivregress ... [fweight=w]` (w = 1 +
  // mod(_n,3)): e(N) 149, e(rmse) 6307.920927689534, e(tss) 1255099859.0067115, and the
  // same under [iweight=w] (e9ab4db6); 98dea851 `ivreg ... [pweight=w]`: e(rmse)
  // 6439.808102093298, e(vce) robust; e21c8be4 `... in 1/60`: e(N) 60.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen w = 1 + mod(_n,3)", s);
    for (const char* wt : {"fweight", "iweight"}) {
      const std::string rc =
          rcOf(std::string("ivregress 2sls price weight (mpg = length turn) [") + wt + "=w]", s);
      w2check(rc == "0" && eNum(s, "N") == 149 && rel(eNum(s, "rmse"), 6307.920927689534, 1e-9) &&
                  rel(eNum(s, "tss"), 1255099859.0067115, 1e-9) && eStr(s, "wtype") == wt,
              std::string("m15 S2a-9: [") + wt + "=w] is the frequency model, N 149, rmse 6307.92 "
              "(bank 0390dc6d / e9ab4db6). rc " + rc + " N " + g17(eNum(s, "N")));
    }
    std::string rc = rcOf("ivreg price weight (mpg = length turn) [pweight=w]", s);
    w2check(rc == "0" && rel(eNum(s, "rmse"), 6439.808102093298, 1e-9) && eStr(s, "vce") == "robust",
            "m15 S2a-9: ivreg [pweight=w] rmse 6439.81, e(vce) robust (bank 98dea851). rc " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn) in 1/60", s);
    w2check(rc == "0" && eNum(s, "N") == 60,
            "m15 S2a-9: `... in 1/60` fits the first 60 rows (bank e21c8be4). rc " + rc);
  }

  // S2a-11 (bank 27a82094581c4273): vce(hac nwest 2) after `tsset t`: e(V)[1,1]
  // (mpg) 1795378.8497968577, e(chi2) 10.42791, e(vce) `hac bartlett 2`, e(vcetype) HAC,
  // e(V_modelbased)[1,1] .039540604348475596.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen t = _n", s);
    (void)rcOf("tsset t", s);
    const std::string rc = rcOf("ivregress 2sls price weight (mpg = length turn), vce(hac nwest 2)", s);
    const auto V = s.eval.resolveEMatrix("V");
    const auto Vmb = s.eval.resolveEMatrix("V_modelbased");
    w2check(rc == "0" && V && rel(V->data[0][0], 1795378.8497968577, 1e-9) &&
                rel(eNum(s, "chi2"), 10.427909539115621, 1e-8) && eStr(s, "vce") == "hac bartlett 2" &&
                eStr(s, "vcetype") == "HAC" && eNum(s, "hac_lag") == 2 && Vmb &&
                rel(Vmb->data[0][0], 0.039540604348475596, 1e-9),
            "m15 S2a-11: vce(hac nwest 2) is Stata's Newey-West 2SLS variance (bank 27a82094). rc " + rc);
  }

  // S2a-12 (bank 298e66b025367fdd): vce(bootstrap, reps(10)) after `set seed 20261110`
  // runs the bootstrap prefix on Stata's draws: e(V)[1,1] 2788078.949724368, e(N_reps)
  // 10, e(vce) bootstrap, e(cmdline) as typed, e(command) without vce().
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("set seed 20261110", s);
    const std::string line = "ivregress 2sls price weight (mpg = length turn), vce(bootstrap, reps(10))";
    const std::string rc = rcOf(line, s);
    const auto V = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && V && rel(V->data[0][0], 2788078.949724368, 1e-9) && eNum(s, "N_reps") == 10 &&
                eStr(s, "vce") == "bootstrap" && eStr(s, "cmdline") == line &&
                eStr(s, "command") == "ivregress 2sls price weight (mpg = length turn)",
            "m15 S2a-12: vce(bootstrap, reps(10)) is the bootstrap prefix's fit (bank 298e66b0). rc " + rc +
                " command `" + eStr(s, "command") + "`");
  }

  // S2a-13: ivregress's specification errors (Stata's shipped ivregress_check2collin /
  // ivregress_checkcollin; the bank has no cell for them): an endogenous regressor also
  // listed as an excluded instrument is r(498) for 2sls, liml and gmm (an abbreviation
  // too); `perfect` lets it be its own instrument, the OLS fit (_b[mpg] -49.51222066635501,
  // `regress price mpg weight`); ivreg makes no such check. The depvar among the
  // regressors is r(498) as well.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    for (const char* e : {"2sls", "liml", "gmm"}) {
      for (const char* inst : {"mpg turn", "mp turn"}) {
        const std::string line = std::string("ivregress ") + e + " price weight (mpg = " + inst + ")";
        const std::string rc = rcOf(line, s);
        w2check(rc.rfind("498 mpg included in both endogenous and excluded exogenous", 0) == 0,
                "m15 S2a-13: `" + line + "` is r(498). Got " + rc);
      }
    }
    std::string rc = rcOf("ivregress 2sls price weight (mpg = mpg turn), perfect", s);
    const auto b = s.eval.resolveEMatrix("b");
    w2check(rc == "0" && b && rel(b->data[0][0], -49.51222066635501, 1e-9),
            "m15 S2a-13: under `perfect` mpg instruments itself, the OLS slope. rc " + rc);
    rc = rcOf("ivreg price weight (mpg = mpg turn)", s);
    w2check(rc == "0", "m15 S2a-13: ivreg has no endogenous-instrument check. rc " + rc);
    rc = rcOf("ivregress 2sls price price (mpg = length turn)", s);
    w2check(rc.rfind("498 price specified as both regressand and exogenous", 0) == 0,
            "m15 S2a-13: the depvar among the exogenous regressors is r(498). Got " + rc);
  }

  // S2a-14: ivregress gmm's cross-products and small algebra in double-double. Bank
  // f9e071af `ivregress gmm price weight (mpg = length turn), i` (igmm, 5 iterations):
  // e(J) .684286796188283, e(V)[1,1] 1974418.5423487304, e(mss) -1767480158.7838154; the
  // exact rational igmm fit (lanes/m15_S2a/r2/exact_gmm.py) has J .68428679617290189, V11
  // 1974418.5414337444. Two-step: exact b[mpg] 1464.9274883309552, rss
  // 2404080630.1795249 (Stata's own rss 2404080624.896607 is 2.2e-9 off it, bank
  // a9d50251). The fit no longer depends on the row order (it moved b by 6e-10 before)
  // and [fw=] equals the expanded data.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    std::string rc = rcOf("ivregress gmm price weight (mpg = length turn), igmm", s);
    const auto V = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && eNum(s, "iterations") == 5 && rel(eNum(s, "J"), 0.684286796188283, 1e-9) &&
                V && rel(V->data[0][0], 1974418.5423487304, 1e-9) &&
                rel(eNum(s, "mss"), -1767480158.7838154, 1e-9),
            "m15 S2a-14: igmm meets the bank's J, V and mss (bank f9e071af). rc " + rc + " J " +
                g17(eNum(s, "J")) + " mss " + g17(eNum(s, "mss")));
    rc = rcOf("ivregress gmm price weight (mpg = length turn)", s);
    const auto b1 = s.eval.resolveEMatrix("b");
    const double bm = b1 ? b1->data[0][0] : std::nan("");
    w2check(rc == "0" && rel(bm, 1464.9274883309552, 1e-12) &&
                rel(eNum(s, "rss"), 2404080630.1795249, 1e-12),
            "m15 S2a-14: two-step gmm is the exact rational fit to 1e-12. rc " + rc + " b " + g17(bm) +
                " rss " + g17(eNum(s, "rss")));
    (void)rcOf("gsort -price", s);
    rc = rcOf("ivregress gmm price weight (mpg = length turn), wmatrix(cluster rep78)", s);
    const auto b2 = s.eval.resolveEMatrix("b");
    const double bc = b2 ? b2->data[0][0] : std::nan("");
    (void)rcOf("sort make", s);
    rc += rcOf("ivregress gmm price weight (mpg = length turn), wmatrix(cluster rep78)", s);
    const auto b3 = s.eval.resolveEMatrix("b");
    w2check(rc == "00" && b3 && rel(bc, b3->data[0][0], 1e-14) && rel(bc, 1034.3727403596661, 1e-12),
            "m15 S2a-14: the clustered fit is the same in any row order and the exact one. rc " + rc +
                " b " + g17(bc));
    (void)rcOf("gen w = 1 + mod(_n,3)", s);
    rc = rcOf("ivregress gmm price weight (mpg = length turn) [fw=w], wmatrix(cluster rep78) igmm", s);
    const double jf = eNum(s, "J");
    (void)rcOf("expand w", s);
    rc += rcOf("ivregress gmm price weight (mpg = length turn), wmatrix(cluster rep78) igmm", s);
    w2check(rc == "00" && rel(jf, eNum(s, "J"), 1e-12),
            "m15 S2a-14: [fw=w] and `expand w` give the same igmm J. rc " + rc + " " + g17(jf) + " " +
                g17(eNum(s, "J")));
  }

  // S2a-15: importance weights take only the unadjusted VCE (Stata's shipped
  // ivregress_2sls / _gmm / _liml; no bank cell): r(101) for gmm's default robust VCE,
  // igmm, and 2sls with vce(robust); gmm with wmatrix(unadjusted) (unadjusted VCE) runs.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen w = 1 + mod(_n,3)", s);
    for (const char* line : {"ivregress gmm price weight (mpg = length turn) [iw=w]",
                             "ivregress gmm price weight (mpg = length turn) [iw=w], igmm",
                             "ivregress liml price weight (mpg = length turn) [iw=w], vce(robust)"}) {
      const std::string rc = rcOf(line, s);
      w2check(rc == "101 iweights not allowed with option vce()",
              std::string("m15 S2a-15: `") + line + "` is r(101). Got " + rc);
    }
    std::string rc = rcOf("ivregress 2sls price weight (mpg = length turn) [iw=w], vce(robust)", s);
    w2check(rc == "101 iweights not allowed with option vce(robust)",
            "m15 S2a-15: 2sls [iw=] vce(robust) is r(101). Got " + rc);
    rc = rcOf("ivregress gmm price weight (mpg = length turn) [iw=w], wmatrix(unadjusted)", s);
    w2check(rc == "0" && eStr(s, "vce") == "unadjusted",
            "m15 S2a-15: gmm [iw=] wmatrix(unadjusted) runs with the unadjusted VCE. rc " + rc);
  }

  // S2a-16: what 2sls's absorb() may not be combined with (Stata's shipped
  // ivregress_2sls; no bank cell): multiway clustering, vce(hac kernel) and noconstant
  // are r(184).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    for (const char* opt : {"vce(cluster rep78 foreign)", "vce(hac bartlett 2)", "noconstant"}) {
      const std::string line =
          std::string("ivregress 2sls price weight (mpg = length turn), absorb(rep78) ") + opt;
      const std::string rc = rcOf(line, s);
      w2check(rc.rfind("184 ", 0) == 0, "m15 S2a-16: `" + line + "` is r(184). Got " + rc);
    }
  }

  // S2a-17: under `perfect` Stata still drops an excluded instrument collinear with
  // the exogenous regressors and the constant or an earlier instrument (Stata's shipped
  // ivregress_check2collin; no bank cell): with l2 = 2*length, `(mpg = length l2),
  // perfect` omits l2 and is the `(mpg = length)` fit, _b[mpg] 1230.758175129071788.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen l2 = 2*length", s);
    const std::string rc = rcOf("ivregress 2sls price weight (mpg = length l2), perfect", s);
    const auto b = s.eval.resolveEMatrix("b");
    w2check(rc == "0" && b && rel(b->data[0][0], 1230.758175129071788, 1e-12) &&
                eStr(s, "exog") == "weight length o.l2",
            "m15 S2a-17: `(mpg = length l2), perfect` omits l2. rc " + rc + " exog `" + eStr(s, "exog") +
                "`");
  }

  // S2a-18: frequency and importance weights are weights in the fit, not repeated rows
  // (Stata's ivregress_weights: e(N) = int(sum(w) + .5)). [fw=w] equals `expand w` (the
  // robust 2SLS V within 5e-12: both carry the sandwich's rounding, 2e-12 and 3e-12
  // off the exact rational V11 1471025.374217947); a weight sum of 6.9e10 fits without
  // memory growing with it; a non-integer iweight runs; a negative fweight is r(402)
  // and a non-integer one r(401), as marksample has them (no bank cell).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen w = 1 + mod(_n,3)", s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg = length turn) [fw=w], vce(robust)", s);
    const auto Vf = s.eval.resolveEMatrix("V");
    const double vf = Vf ? Vf->data[0][0] : std::nan("");
    w2check(rc == "0" && rel(vf, 1471025.374217947, 5e-12),
            "m15 S2a-18: [fw=w] robust V11 is the exact one to 5e-12. rc " + rc + " " + g17(vf));
    (void)rcOf("gen long wbig = 1000000000", s);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn) [fw=wbig]", s);
    w2check(rc == "0" && eNum(s, "N") == 74e9,
            "m15 S2a-18: a weight sum of 7.4e10 fits, e(N) 7.4e10. rc " + rc + " N " + g17(eNum(s, "N")));
    (void)rcOf("gen wf = 1 + mod(_n,3)/2", s);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn) [iw=wf]", s);
    w2check(rc == "0" && eNum(s, "N") == 112,
            "m15 S2a-18: a non-integer iweight runs, e(N) int(111.5 + .5) = 112. rc " + rc + " N " +
                g17(eNum(s, "N")));
    rc = rcOf("ivregress 2sls price weight (mpg = length turn) [fw=wf]", s);
    w2check(rc.rfind("401", 0) == 0, "m15 S2a-18: a non-integer fweight is r(401). Got " + rc);
    (void)rcOf("gen wn = -1 + 2*(_n>1)", s);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn) [fw=wn]", s);
    w2check(rc.rfind("402", 0) == 0, "m15 S2a-18: a negative fweight is r(402). Got " + rc);
    (void)rcOf("expand w", s);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), vce(robust)", s);
    const auto Ve = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && Ve && rel(Ve->data[0][0], vf, 5e-12),
            "m15 S2a-18: `expand w` gives the [fw=w] V11 to 5e-12. rc " + rc);
  }

  // S2a-10: ivregress gmm's wmatrix() and igmm on nlsw88. Bank 9e16013c
  // `wmatrix(cluster industry) vce(cluster industry)`: _b[tenure] 3.733227521009951, e(J)
  // 2.197346884685173; c95c92bd `wmatrix(unadjusted)`: 3.248055565145563, J
  // 1.7778815554321798, e(vce) unadjusted; a383689a `wmatrix(robust) vce(unadjusted)`:
  // 3.2057622068013814; 76156c16 `igmm wmatrix(cluster industry)`: 5.486028851817963,
  // J 1.020959986164275, 19 iterations.
  if (std::ifstream(cecon::to_native_path(nlsw)).good()) {
    piet::SessionState s(workdir);
    (void)rcOf("use " + nlsw + ", clear", s);
    struct Arm {
      const char* opts;
      double b, J, its;
      const char* vce;
      const char* wm;
    };
    for (const Arm& a : {Arm{"wmatrix(cluster industry) vce(cluster industry)", 3.733227521009951,
                             2.197346884685173, 1, "cluster", "cluster industry"},
                         Arm{"wmatrix(unadjusted)", 3.248055565145563, 1.7778815554321798, 1,
                             "unadjusted", "unadjusted"},
                         Arm{"wmatrix(robust) vce(unadjusted)", 3.2057622068013814,
                             1.811679801444247, 1, "unadjusted", "robust"},
                         Arm{"igmm wmatrix(cluster industry)", 5.486028851817963,
                             1.020959986164275, 19, "cluster", "cluster industry"}}) {
      const std::string line = std::string("ivregress gmm wage ttl_exp (tenure = age hours), ") + a.opts;
      const std::string rc = rcOf(line, s);
      const auto b = s.eval.resolveEMatrix("b");
      w2check(rc == "0" && b && rel(b->data[0][0], a.b, 1e-8) && rel(eNum(s, "J"), a.J, 1e-8) &&
                  eNum(s, "iterations") == a.its && eStr(s, "vce") == a.vce &&
                  eStr(s, "wmatrix") == a.wm,
              "m15 S2a-10: `" + line + "` matches the bank (b, J, iterations, vce, wmatrix). rc " +
                  rc + " J " + g17(eNum(s, "J")) + " its " + g17(eNum(s, "iterations")));
    }
  }

  // S2a-19: vce(jackknife) hands the fit to the jackknife prefix with the default
  // exp_list _b: replicates stored as float, e(V) = (n-1)/n * sum of the replicates'
  // cross-deviations, e(b_jk) = n*b - (n-1)*mean, t(n-1), the model F on e(V), the
  // inner e() copied (bank eff1ffafa3e22222).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg = length turn), vce(jackknife)", s);
    const std::string v = matrixClose(
        s, "V", 3,
        {13061667.51508434, 79222.87733421946, -515284111.1695798, 79222.87733421946, 481.47652632289976,
         -3128621.674953453, -515284111.1695798, -3128621.674953453, 20339409239.27143},
        1e-12);
    const std::string bjk =
        matrixClose(s, "b_jk", 1, {-1027.2094976800436, -4.311955388251704, 40563.538193972316}, 1e-9);
    w2check(rc == "0" && v.empty() && bjk.empty() && rel(eNum(s, "F"), 2.0723296933531614, 1e-9) &&
                eNum(s, "df_r") == 73 && eNum(s, "N_reps") == 74 && eNum(s, "N_misreps") == 0 &&
                eNum(s, "k_eexp") == 3 && eNum(s, "k_exp") == 0 && eStr(s, "cmd") == "ivregress" &&
                eStr(s, "prefix") == "jackknife" && eStr(s, "vce") == "jackknife" &&
                eStr(s, "vcetype") == "Jackknife" && eStr(s, "nfunction") == "e(N)" &&
                eStr(s, "exp1") == "_b[mpg]" &&
                eStr(s, "cmdline") == "ivregress 2sls price weight (mpg = length turn), vce(jackknife)" &&
                eStr(s, "command") == "ivregress 2sls price weight (mpg = length turn)" &&
                eStr(s, "endog") == "mpg" && s.eval.resolveEMatrix("V_modelbased").has_value(),
            "m15 S2a-19: `ivregress ..., vce(jackknife)` is the jackknife of _b (bank eff1ffaf). rc " + rc +
                " " + v + " " + bjk + " F " + g17(eNum(s, "F")));
    rc = rcOf("matrix jkT = r(table)", s);
    const std::string dims = rcOf("assert rowsof(jkT) == 9 & colsof(jkT) == 3 & jkT[7,1] == 73", s);
    w2check(rc == "0" && dims == "0", "m15 S2a-19: r(table) 9 x 3 on t(73). rc " + rc + " / " + dims);
    // The prefix form on regress matches regress's own vce(jackknife) record (bank 78dbdbc9).
    rc = rcOf("jackknife: regress price mpg weight", s);
    const std::string vr = matrixClose(
        s, "V", 3,
        {10950.792826728444, 77.34438070158532, -466075.21214874403, 77.34438070158532, 0.7100360468843545,
         -3711.7962008773084, -466075.21214874403, -3711.7962008773084, 20968668.992268935},
        1e-12);
    w2check(rc == "0" && vr.empty() && rel(eNum(s, "F"), 13.528809171861457, 1e-9) &&
                eStr(s, "cmd") == "regress" && eStr(s, "cmdline") == "jackknife : regress price mpg weight",
            "m15 S2a-19: `jackknife: regress price mpg weight` is bank 78dbdbc9's jackknife. rc " + rc + " " +
                vr);
    rc = rcOf("jackknife: regress price mpg [aw=weight]", s);
    w2check(rc.rfind("101", 0) == 0, "m15 S2a-19: aweights without force are r(101). Got " + rc);
    rc = rcOf("jackknife, reps(5): regress price mpg", s);
    w2check(rc != "0", "m15 S2a-19: reps() is not a jackknife option. Got " + rc);
  }
  // S2a-20: weighted liml (ivregress_liml: every cross-product weighted, aw/pw rescaled
  // to sum to N, rss = sum w e^2, robust meat w^2 (z e)(z e)', cluster (sum w z e)).
  // Pinned to an exact-arithmetic computation of those formulas (lanes/m15_S2a/r3/
  // limlexact.py) and to `expand w`; no bank cell has a weighted liml.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen int w = 1 + mod(_n*7, 4)", s);
    (void)rcOf("gen double wa = w * 0.37", s);
    (void)rcOf("gen int cl = mod(_n, 5)", s);
    std::string rc = rcOf("ivregress liml price weight (mpg = length turn) [fw=w]", s);
    std::string b = matrixClose(s, "b", 1, {1363.6706676921071, 9.795138062049082, -52495.50641009979}, 1e-12);
    w2check(rc == "0" && b.empty() && eNum(s, "N") == 187 && rel(eNum(s, "rss"), 5122594236.529858, 1e-12) &&
                rel(s.eval.resolveEMatrix("V")->data[0][0], 294332.79369684274, 1e-12),
            "m15 S2a-20: liml [fw=w] is the exact weighted fit, e(N) 187. rc " + rc + " " + b);
    const auto Vfw = s.eval.resolveEMatrix("V");
    rc = rcOf("ivregress liml price weight (mpg = length turn) [aw=wa], vce(robust)", s);
    const auto Va = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && eNum(s, "N") == 74 && Va && rel(Va->data[0][0], 1537254.4587552932, 1e-11) &&
                rel(Va->data[2][2], 2312961235.817924, 1e-11) && rel(eNum(s, "rss"), 2027122852.958339, 1e-12),
            "m15 S2a-20: liml [aw=] vce(robust) is the exact weighted sandwich. rc " + rc);
    rc = rcOf("ivregress liml price weight (mpg = length turn) [aw=wa], vce(cluster cl) small", s);
    const auto Vc = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && Vc && rel(Vc->data[0][0], 921383.0840777248, 1e-11) &&
                rel(Vc->data[2][2], 1291837091.1089864, 1e-11),
            "m15 S2a-20: liml [aw=] vce(cluster) small is the exact weighted cluster sandwich. rc " + rc);
    rc = rcOf("ivregress liml price weight (mpg = length turn) [iw=w], small", s);
    w2check(rc == "0" && rel(s.eval.resolveEMatrix("V")->data[0][0], 299131.69794189994, 1e-12),
            "m15 S2a-20: liml [iw=w] small is the [fw=w] fit on N - k. rc " + rc);
    rc = rcOf("ivregress liml price weight (mpg = length turn) [iw=w], vce(robust)", s);
    w2check(rc.rfind("101", 0) == 0, "m15 S2a-20: liml [iw=] vce(robust) is r(101). Got " + rc);
    (void)rcOf("expand w", s);
    rc = rcOf("ivregress liml price weight (mpg = length turn)", s);
    const auto Vx = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && Vfw && Vx && rel(Vx->data[1][1], Vfw->data[1][1], 1e-12) && eNum(s, "N") == 187,
            "m15 S2a-20: `expand w` gives the [fw=w] liml V. rc " + rc);
  }
  // S2a-21: absorb() with weights projects with the weighted group means and adds back
  // the weighted means (_hdfe_map project_var): [aw=] slopes and V equal the i.rep78
  // dummy fit's, _cons is ybar_w - xbar_w'b, and [fw=w] equals `expand w`.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen int w = 1 + mod(_n*7, 4)", s);
    (void)rcOf("gen double wa = w * 0.37", s);
    std::string rc = rcOf("ivregress 2sls price weight i.rep78 (mpg = length turn) [aw=wa], vce(robust)", s);
    const auto bd = s.eval.resolveEMatrix("b");
    const auto Vd = s.eval.resolveEMatrix("V");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length turn) [aw=wa], absorb(rep78) vce(robust)", s);
    const auto ba = s.eval.resolveEMatrix("b");
    const auto Va = s.eval.resolveEMatrix("V");
    w2check(rc == "0/0" && bd && ba && Vd && Va && rel(ba->data[0][0], bd->data[0][0], 1e-12) &&
                rel(ba->data[0][1], bd->data[0][1], 1e-12) && rel(Va->data[0][0], Vd->data[0][0], 1e-11) &&
                rel(Va->data[1][1], Vd->data[1][1], 1e-11),
            "m15 S2a-21: absorb(rep78) [aw=] slopes and robust V are the dummy fit's. rc " + rc);
    const double cons = ba ? ba->data[0][2] : std::nan("");
    (void)rcOf("quietly summarize price [aw=wa] if !missing(rep78)", s);
    const double my = s.eval.rValues.find("mean") ? *s.eval.rValues.find("mean") : std::nan("");
    (void)rcOf("quietly summarize mpg [aw=wa] if !missing(rep78)", s);
    const double mm = s.eval.rValues.find("mean") ? *s.eval.rValues.find("mean") : std::nan("");
    (void)rcOf("quietly summarize weight [aw=wa] if !missing(rep78)", s);
    const double mw = s.eval.rValues.find("mean") ? *s.eval.rValues.find("mean") : std::nan("");
    w2check(ba && rel(cons, my - ba->data[0][0] * mm - ba->data[0][1] * mw, 1e-11),
            "m15 S2a-21: _cons is the weighted-mean shift. " + g17(cons));
    rc = rcOf("ivregress 2sls price weight (mpg = length turn) [fw=w], absorb(rep78) small", s);
    const auto Vf = s.eval.resolveEMatrix("V");
    const double tssf = eNum(s, "tss");
    const double Nf = eNum(s, "N");
    (void)rcOf("expand w", s);
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length turn), absorb(rep78) small", s);
    const auto Vx = s.eval.resolveEMatrix("V");
    w2check(rc == "0/0" && Vf && Vx && rel(Vf->data[0][0], Vx->data[0][0], 1e-11) &&
                rel(tssf, eNum(s, "tss"), 1e-12) && eNum(s, "N") == Nf && Nf > 74,
            "m15 S2a-21: absorb(rep78) [fw=w] small equals `expand w`. rc " + rc);
  }
  // S2a-22: dfabsorb with two absorbed variables: the second one's df is its levels less
  // the connected components of the two level sets (here 3), so the small-sample fit
  // equals the dummy-variable fit (df_r 66); without it df_a is levels - 1 summed.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen int a = mod(_n, 4)", s);
    (void)rcOf("gen int g = cond(a < 2, mod(_n, 3), 3 + mod(_n, 2))", s);
    std::string rc = rcOf("ivregress 2sls price weight i.a i.g (mpg = length turn), small", s);
    const auto Vd = s.eval.resolveEMatrix("V");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length turn), absorb(a g) dfabsorb small", s);
    const auto Va = s.eval.resolveEMatrix("V");
    const std::string dfm = matrixClose(s, "dfabsorb", 1, {3, 2}, 0);
    w2check(rc == "0/0" && Vd && Va && rel(Va->data[0][0], Vd->data[0][0], 1e-10) && dfm.empty() &&
                eNum(s, "df_a") == 5 && eNum(s, "df_r") == 66 && eNum(s, "adjdf") == 1,
            "m15 S2a-22: absorb(a g) dfabsorb is the dummy fit's dof. rc " + rc + " " + dfm);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), absorb(a g) small", s);
    w2check(rc == "0" && eNum(s, "df_a") == 7 && eNum(s, "df_r") == 64 && eNum(s, "adjdf") == 0,
            "m15 S2a-22: without dfabsorb df_a is the levels - 1 summed. rc " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), dfabsorb", s);
    w2check(rc.rfind("198", 0) == 0, "m15 S2a-22: dfabsorb without absorb() is r(198). Got " + rc);
  }
  // Leave-one-cluster-out (bank 97b5e597 `regress wage tenure ttl_exp union if
  // !missing(industry), vce(jackknife, cluster(industry))`; fef65f52 without the if:
  // a missing cluster value is r(459)).
  if (std::ifstream(cecon::to_native_path(nlsw)).good()) {
    piet::SessionState s(workdir);
    (void)rcOf("use " + nlsw + ", clear", s);
    std::string rc =
        rcOf("jackknife, cluster(industry): regress wage tenure ttl_exp union if !missing(industry)", s);
    const std::string v = matrixClose(
        s, "V", 4,
        {0.0003289972779937669, -0.0002039165029404786, 0.0029634313471230667, -0.0015260674840235568,
         -0.0002039165029404786, 0.00043484319201337387, -0.0001602399614400881, -0.0005210879264037318,
         0.0029634313471230667, -0.0001602399614400881, 0.10577075162071033, -0.052305344416021714,
         -0.0015260674840235568, -0.0005210879264037318, -0.052305344416021714, 0.07935900183395163},
        1e-12);
    w2check(rc == "0" && v.empty() && eNum(s, "N_clust") == 12 && eNum(s, "df_r") == 11 &&
                rel(eNum(s, "F"), 114.41764475271314, 1e-9) && eStr(s, "clustvar") == "industry",
            "m15 S2a-19: cluster(industry) jackknife is bank 97b5e597's. rc " + rc + " " + v);
    rc = rcOf("jackknife, cluster(industry): regress wage tenure ttl_exp union", s);
    w2check(rc.rfind("459", 0) == 0, "m15 S2a-19: a missing cluster value is r(459) (bank fef65f52). Got " + rc);
  }

  // The dispatched line's blocks (empty on a throw).
  auto blocksOf = [](const std::string& cmd, piet::SessionState& s) {
    try {
      const ojson b = piet::dispatch(cmd, s);
      return b.is_array() ? b : ojson::array();
    } catch (const std::exception&) {
      return ojson::array();
    }
  };

  // S2a-23..25 (review 2, MED-1..3; references lanes/m15_S2a/review2/jk/ref.py and
  // bigfw2.do). MED-1: an r-class command deletes from its own if/in rows (Stata marks
  // the sample from the command's if/in). MED-2: n(exp) is evaluated after each
  // replicate, never expanded against the previous command's r()/e(). MED-3: the
  // first-stage F's residual dof under a frequency-weight sum past 2^31.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    std::string rc = rcOf("jackknife m=r(mean), nodots: summarize price if foreign", s);
    const std::string vg = matrixClose(s, "V", 1, {312474.26264207676}, 1e-9);
    w2check(rc == "0" && eNum(s, "N") == 22 && eNum(s, "N_reps") == 22 && vg.empty(),
            "m15 S2a-23: jackknife of summarize ... if foreign deletes from its 22 rows. rc " + rc + " " + vg);
    rc = rcOf("jackknife m=r(mean), nodots: summarize price in 1/30", s);
    const std::string vh = matrixClose(s, "V", 1, {471059.38240318536}, 1e-9);
    w2check(rc == "0" && eNum(s, "N") == 30 && vh.empty(),
            "m15 S2a-23: jackknife of summarize ... in 1/30 deletes from rows 1-30. rc " + rc + " " + vh);
    (void)rcOf("quietly summarize price", s);
    rc = rcOf("jackknife r(mean), n(r(N)) nodots: summarize mpg", s);
    w2check(rc == "0" && eNum(s, "N") == 74 && eStr(s, "nfunction") == "r(N)",
            "m15 S2a-24: n(r(N)) is evaluated per replicate, not as the previous r(N). rc " + rc);
    (void)rcOf("ereturn clear", s);
    rc = rcOf("jackknife, n(e(N)) nodots: regress price mpg weight", s);
    w2check(rc == "0" && eNum(s, "N_reps") == 74 && eStr(s, "nfunction") == "e(N)",
            "m15 S2a-24: n(e(N)) after ereturn clear. rc " + rc);
    (void)rcOf("gen double wb = 1000000000", s);
    rc = rcOf("quietly ivregress 2sls price weight (mpg = length turn) [fw=wb]", s);
    double F = std::nan("");
    for (const auto& b : blocksOf("estat firststage", s))
      if (b.is_object() && b.value("estimator", std::string()) == "estat_firststage" &&
          b.contains("firststage") && b["firststage"].is_array() && !b["firststage"].empty())
        F = b["firststage"][0].value("F", std::nan(""));
    w2check(rc == "0" && rel(F, 1.0713976654613917 * (7.4e10 - 4.0) / 70.0, 1e-9),
            "m15 S2a-25: first-stage F with an fweight sum of 7.4e10. rc " + rc + " F " + g17(F));
  }
  // S2a-26 (review 2, MED-4): ivregress gmm with a cluster weight matrix needs at least as
  // many clusters in the sample as [exog constant instruments] (here 4), else r(498).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen c3 = mod(_n,3)", s);
    (void)rcOf("gen c4 = mod(_n,4)", s);
    (void)rcOf("gen w = 1 + mod(_n,3)", s);
    for (const std::string tail : {", wmatrix(cluster foreign)", ", wmatrix(cluster c3)",
                                   ", wmatrix(cluster c3) igmm", " [fw=w], wmatrix(cluster c3)",
                                   " if c4 < 3, wmatrix(cluster c4)"}) {
      const std::string rc = rcOf("ivregress gmm price weight (mpg = length turn)" + tail, s);
      w2check(rc.rfind("498 insufficient number of clusters", 0) == 0,
              "m15 S2a-26: `..." + tail + "` is r(498). Got " + rc);
    }
    const std::string rc = rcOf("ivregress gmm price weight (mpg = length turn), wmatrix(cluster c4)", s);
    w2check(rc == "0" && eNum(s, "N_clust") == 4, "m15 S2a-26: four clusters fit. rc " + rc);
  }
  // S2a-27 (review 2, MED-5): liml drops an instrument collinear with another or with an
  // exogenous regressor, as 2sls does (ivregress_checkcollin); kappa is then the fit
  // without it (1.0067869523729984, the liml arm above).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen l2 = 2*length", s);
    std::string rc = rcOf("ivregress liml price weight (mpg = length l2 turn)", s);
    w2check(rc == "0" && rel(eNum(s, "kappa"), 1.0067869523729984, 1e-12) &&
                eStr(s, "exog") == "weight length o.l2 turn",
            "m15 S2a-27: liml omits l2 (o.l2). rc " + rc + " exog " + eStr(s, "exog"));
    rc = rcOf("ivregress liml price weight (mpg = weight turn length)", s);
    w2check(rc == "0" && rel(eNum(s, "kappa"), 1.0067869523729984, 1e-12),
            "m15 S2a-27: liml drops an instrument that is an exogenous regressor. rc " + rc);
    (void)rcOf("gen w2 = 2*weight", s);
    rc = rcOf("ivregress liml price weight (mpg = w2)", s);
    w2check(rc.rfind("481", 0) == 0, "m15 S2a-27: liml left under-identified is r(481). Got " + rc);
  }
  // S2a-28..30 (review 2, LOW-1..3): a mixed exp_list (named and unnamed, _jk_# by
  // position; V[2,2] the _b jackknife's .7100360468843545, bank 78dbdbc9), the vce()
  // spellings _vce_parserun admits, and ivregress's header and footnote under jackknife
  // (bank eff1ffafa3e22222 .rec lines 56-69).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    std::string rc = rcOf("jackknife a=_b[mpg] (_b[weight]), nodots: regress price mpg weight", s);
    const auto b = s.eval.resolveEMatrix("b");
    const auto V = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && b && b->colnames == std::vector<std::string>{"a", "_jk_2"} && V &&
                rel(V->data[1][1], 0.7100360468843545, 1e-9),
            "m15 S2a-28: `a=_b[mpg] (_b[weight])` is a, _jk_2. rc " + rc);
    rc = rcOf("jackknife m=r(mean) + 1, nodots: summarize price", s);
    w2check(rc.rfind("198", 0) == 0, "m15 S2a-28: an unbound expression is r(198). Got " + rc);
    for (const std::string v : {"jk", "jknife", "jacknife", "jackn"}) {
      rc = rcOf("ivregress 2sls price weight (mpg = length turn), vce(" + v + ")", s);
      w2check(rc == "0" && eStr(s, "vce") == "jackknife" && eNum(s, "N_reps") == 74,
              "m15 S2a-29: vce(" + v + ") is the jackknife. rc " + rc);
    }
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), vce(bs, reps(3) seed(1))", s);
    w2check(rc == "0" && eStr(s, "vce") == "bootstrap" && eNum(s, "N_reps") == 3,
            "m15 S2a-29: vce(bs, ...) is the bootstrap. rc " + rc);
    std::string shown;
    for (const auto& bl : blocksOf("ivregress 2sls price weight (mpg = length turn), vce(jackknife)", s))
      if (bl.is_object() && bl.value("type", std::string()) == "display") shown += bl.value("text", std::string()) + "\n";
    const std::string pad(50, ' ');
    for (const std::string want :
         {pad + "F(  2,    73)   =       2.07\n", pad + "Root MSE        =     5575.3\n",
          std::string("       price | Coefficient"), std::string("Endogenous: mpg\n"),
          std::string("Exogenous:  weight length turn\n")})
      w2check(shown.find(want) != std::string::npos, "m15 S2a-30: the jackknife table shows `" + want + "`");
  }
  // S2a-31 (review 2, LOW-4; round 6): absorb() terms. With no categorical term beside
  // them, Stata's absorb code (_hdfe_map.mata) absorbs the constant together with the
  // slope terms and adds each variable's mean back, so the slopes and their variance are
  // those of the regression with ibn.cat#c.x and a constant included (to 1e-10; an exact
  // rational 2SLS puts the absorbed fit nearer, 1.5e-13 against 1e-11) and _cons is
  // ybar - xbar'b over the sample, with V(_cons) = s^2/N + xbar'V(b)xbar under iid (the
  // withdrawn round-4 ruling took the explicit regression's intercept instead); a#b is the
  // group of a and b, i.v is v; the projection settings are posted in e(map_*), stop
  // nothing early (R2) and are checked as _parse_absorb checks them.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen c6 = mod(_n,6)", s);
    auto num = [&s](const std::string& expr) {
      const auto v = piet::eval::evalArith(expr, &s.eval);
      try {
        return v.has_value() ? std::stod(*v) : std::nan("");
      } catch (const std::exception&) {
        return std::nan("");
      }
    };
    for (const std::string o : {"", ", vce(robust)", ", small", ", vce(cluster c6)"}) {
      std::string rc = rcOf("ivregress 2sls price weight ibn.rep78#c.length (mpg = turn displacement)" + o, s);
      const auto bE = s.eval.resolveEMatrix("b");
      const auto VE = s.eval.resolveEMatrix("V");
      rc += "/" + rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(rep78#c.length)" + o, s);
      const auto bA = s.eval.resolveEMatrix("b");
      const auto VA = s.eval.resolveEMatrix("V");
      bool ok = rc == "0/0" && bE && VE && bA && VA && bA->data[0].size() == 3 && VA->data.size() == 3;
      if (ok)
        for (int i = 0; i < 2; ++i) {
          ok = ok && std::fabs(bA->data[0][i] - bE->data[0][i]) <= 1e-10 * (1 + std::fabs(bE->data[0][i]));
          for (int j = 0; j < 2; ++j)
            ok = ok && std::fabs(VA->data[i][j] - VE->data[i][j]) <= 1e-10 * (1 + std::fabs(VE->data[i][j]));
        }
      for (const char* c : {"quietly summarize price if e(sample)", "scalar yb = r(mean)",
                            "quietly summarize mpg if e(sample)", "scalar m1 = r(mean)",
                            "quietly summarize weight if e(sample)", "scalar m2 = r(mean)"})
        rc += "/" + rcOf(c, s);
      const double cref = num("scalar(yb) - scalar(m1)*_b[mpg] - scalar(m2)*_b[weight]");
      const double vref = num("e(rmse)^2/e(N) + scalar(m1)^2*el(e(V),1,1) + 2*scalar(m1)*scalar(m2)*el(e(V),1,2) + "
                              "scalar(m2)^2*el(e(V),2,2)");
      ok = ok && bA && VA && rel(bA->data[0][2], cref, 1e-10) &&
           (o != "" && o != ", small" ? true : rel(VA->data[2][2], vref, 1e-10));
      w2check(ok && eNum(s, "df_a") == 5 && eStr(s, "absvar") == "c.length#rep78",
              "m15 S2a-31: absorb(rep78#c.length)" + o + " has the ibn.rep78#c.length slopes and _cons ybar - xbar'b. rc " +
                  rc + " _cons " + (bA ? g17(bA->data[0][2]) : "-") + " want " + g17(cref));
    }
    (void)rcOf("egen rf = group(rep78 foreign)", s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg = length turn), absorb(rf)", s);
    const double bg = eNum(s, "df_a");
    const auto bRf = s.eval.resolveEMatrix("b");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length turn), absorb(rep78#foreign)", s);
    const auto bAb = s.eval.resolveEMatrix("b");
    w2check(rc == "0/0" && bRf && bAb && rel(bAb->data[0][0], bRf->data[0][0], 1e-12) && eNum(s, "df_a") == bg &&
                eStr(s, "absvar") == "foreign#rep78",
            "m15 S2a-31: absorb(rep78#foreign) is the group of rep78 and foreign. rc " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), absorb(rep78 foreign)", s);
    const auto b0 = s.eval.resolveEMatrix("b");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length turn), absorb(i.rep78 foreign, cimmino) "
                     "tolerance(1e-4) iterate(3) apcriterion(mean) nolog",
                     s);
    const auto b1 = s.eval.resolveEMatrix("b");
    w2check(rc == "0/0" && b0 && b1 && b0->data[0] == b1->data[0] && eStr(s, "map_method") == "cimmino" &&
                eNum(s, "map_iterate") == 3 && eNum(s, "map_tolerance") == 1e-4 && eStr(s, "map_log") == "0" &&
                eStr(s, "map_apcrit") == "mean" && eNum(s, "converged") == 1 && eStr(s, "absvar") == "rep78 foreign",
            "m15 S2a-31: the projection settings are posted and change no number. rc " + rc);
    // _parse_absorb: `set iterlog off` turns the absorb log off as nolog does
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), absorb(rep78 foreign)", s);
    const std::string logOn = eStr(s, "map_log");
    (void)rcOf("set iterlog off", s);
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length turn), absorb(rep78 foreign)", s);
    const std::string logOff = eStr(s, "map_log");
    (void)rcOf("set iterlog on", s);
    w2check(rc == "0/0" && logOn == "1" && logOff == "0",
            "m15 S2a-31: e(map_log) is 0 under set iterlog off. rc " + rc + " " + logOn + "/" + logOff);
    const std::pair<const char*, const char*> bad[] = {
        {"absorb(rep78 foreign, halperin cimmino)", "184"}, {"absorb(rep78 foreign) tolerance(-1)", "198"},
        {"absorb(rep78 foreign) iterate(2.5)", "198"},      {"absorb(rep78 foreign) apcriterion(max mean)", "184"},
        {"absorb(L.rep78)", "198"},                         {"absorb(rep78, bogus)", "198"},
        {"tolerance(1e-4)", "198"},                         {"absorb(make#rep78)", "109"}};
    for (const auto& [o, want] : bad) {
      const std::string r = rcOf(std::string("ivregress 2sls price weight (mpg = length turn), ") + o, s);
      w2check(r.rfind(want, 0) == 0, std::string("m15 S2a-31: `") + o + "` is r(" + want + "). Got " + r);
    }
  }
  // S2a-32 (review 2, LOW-5; round 6): dfabsorb with three absorbed categorical variables.
  // Stata's adjustment is a compiled routine; [R] areg describes it as a level graph per
  // pair of absorbed variables that misses collinearity among three or more (an upper
  // bound), so the exact rank of the indicator sets (the withdrawn round-4 ruling) is not
  // Stata's count and the per-variable split of the pairwise counts is not documented:
  // refused by name. Two variables keep levels - 1 and levels - components.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen int a = mod(_n, 4)", s);
    (void)rcOf("gen int g = cond(a < 2, mod(_n, 3), 3 + mod(_n, 2))", s);
    (void)rcOf("gen int h = mod(_n, 5)", s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg = length turn), absorb(a g h) dfabsorb small", s);
    w2check(rc.find("not implemented") != std::string::npos,
            "m15 S2a-32: absorb(a g h) dfabsorb is refused by name. Got " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = length turn), absorb(a g) dfabsorb small", s);
    // level graph of a and g: {a0 a1 g0 g1 g2}, {a2 g3}, {a3 g4}
    const std::string dfm = matrixClose(s, "dfabsorb", 1, {3, 2}, 0);
    w2check(rc == "0" && dfm.empty() && eNum(s, "df_a") == 5 && eNum(s, "df_r") == 66,
            "m15 S2a-32: absorb(a g) dfabsorb nets g's components with a: df 3 and 5 - 3. rc " + rc + " " + dfm);
  }
  // S2a-33 (review 3, HIGH-1): a regressor, instrument or the constant that the absorbed
  // terms (categorical or slope) span is omitted with ivregress_absorb's note and an
  // `o.` name, and the fit runs on the rest. References: exact rational 2SLS of the
  // regression with the terms included (lanes/m15_S2a/r5/exact.py s5B, s8A).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    auto shownOf = [&](const std::string& cmd, std::string* rc) {
      std::string shown;
      const ojson bl = blocksOf(cmd, s);
      *rc = "0";
      for (const auto& b : bl) {
        if (!b.is_object()) continue;
        if (b.value("type", std::string()) == "display") shown += b.value("text", std::string()) + "\n";
        if (b.value("type", std::string()) == "error") *rc = "err";
      }
      return shown;
    };
    std::string rc;
    std::string shown = shownOf(
        "ivregress 2sls price weight (mpg = turn displacement), absorb(foreign#c.length foreign#c.turn) small", &rc);
    const auto b5 = s.eval.resolveEMatrix("b");
    const auto V5 = s.eval.resolveEMatrix("V");
    w2check(rc == "0" && b5 && V5 && rel(b5->data[0][0], -5991.17112227453, 1e-9) &&
                rel(V5->data[0][0], 950875031.3036736, 1e-9) && eNum(s, "df_r") == 67 &&
                eStr(s, "insts") == "weight o.turn displacement" &&
                shown.find("note: turn omitted because of collinearity with one or more absorb variables.") !=
                    std::string::npos,
            "m15 S2a-33: an excluded instrument the slope terms span is o.turn. rc " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(foreign#c.length foreign#c.weight)", s);
    const auto b8 = s.eval.resolveEMatrix("b");
    w2check(rc == "0" && b8 && b8->colnames.size() == 3 && b8->colnames[1] == "o.weight" && b8->data[0][1] == 0.0 &&
                rel(b8->data[0][0], -54.22659731360999, 1e-9) && eStr(s, "exogr") == "o.weight",
            "m15 S2a-33: an exogenous regressor the slope terms span is o.weight. rc " + rc);
    shown = shownOf("ivregress 2sls price weight foreign (mpg = turn displacement), absorb(foreign)", &rc);
    const auto bF = s.eval.resolveEMatrix("b");
    std::string rc2 = rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(foreign)", s);
    const auto bF0 = s.eval.resolveEMatrix("b");
    w2check(rc == "0" && rc2 == "0" && bF && bF0 && bF->colnames.size() == 4 && bF->colnames[2] == "o.foreign" &&
                rel(bF->data[0][0], bF0->data[0][0], 1e-12) &&
                shown.find("note: foreign omitted because of collinearity with the absorb variable.") !=
                    std::string::npos,
            "m15 S2a-33: a regressor an absorbed factor spans is o.foreign. rc " + rc + "/" + rc2);
    rc = rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(foreign#c.mpg)", s);
    const auto bE = s.eval.resolveEMatrix("b");
    w2check(rc == "0" && bE && bE->colnames.size() == 3 && bE->colnames[0] == "o.mpg" && eStr(s, "instd") == "o.mpg",
            "m15 S2a-33: an instrumented regressor the slope terms span is o.mpg. rc " + rc);
    for (const std::string a : {"c.weight", "rep78#c.weight", "rep78 foreign#c.weight"}) {
      rc = rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(" + a + ")", s);
      w2check(rc == "0" && eStr(s, "exogr") == "o.weight", "m15 S2a-33: absorb(" + a + ") omits weight. rc " + rc);
    }
    rc = rcOf("ivregress 2sls price weight (mpg = turn displacement length), absorb(c.length)", s);
    w2check(rc == "0" && eStr(s, "insts") == "weight turn displacement o.length",
            "m15 S2a-33: absorb(c.length) omits the instrument length. rc " + rc);
    // slope terms that span the constant (rep78#c.one): the mean shift, slopes as the
    // regression with ibn.rep78#c.one
    (void)rcOf("gen one = 1", s);
    rc = rcOf("ivregress 2sls price weight ibn.rep78#c.one (mpg = turn displacement)", s);
    const auto bX = s.eval.resolveEMatrix("b");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(rep78#c.one)", s);
    const auto bA = s.eval.resolveEMatrix("b");
    w2check(rc == "0/0" && bX && bA && rel(bA->data[0][0], bX->data[0][0], 1e-10) &&
                rel(bA->data[0][1], bX->data[0][1], 1e-10),
            "m15 S2a-33: absorb(rep78#c.one) keeps the constant and is the ibn.rep78#c.one fit. rc " + rc);
  }
  // S2a-34 (review 3, MED-1; round 6): the absorbed degrees of freedom of slope terms.
  // Stata's count (_hdfe_map.mata): a bare `c.x` beside `c.x#cat` is dropped with a note,
  // `c.x#cat` takes its factor's levels, `c.x` one, and dfabsorb nets only categorical
  // variables, two or more of them, so slope terms keep that count under dfabsorb too
  // (the withdrawn round-5 ruling took the exact rank: c.length c.tw with tw = 2*length
  // was df_a 1; Stata's code counts 2).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen tw = 2*length", s);
    std::string rc;
    std::string shown;
    for (const auto& b : blocksOf("ivregress 2sls price weight (mpg = turn displacement), absorb(rep78##c.length) small", s))
      if (b.is_object() && b.value("type", std::string()) == "display") shown += b.value("text", std::string()) + "\n";
    w2check(eNum(s, "df_a") == 9 && eNum(s, "df_r") == 57 && eStr(s, "absvar") == "rep78 c.length#rep78" &&
                matrixClose(s, "dfabsorb", 1, {4, 5}, 0).empty() &&
                shown.find("note: absorbed term c.length is collinear with c.length#rep78; term will be dropped.") !=
                    std::string::npos,
            "m15 S2a-34: rep78##c.length drops c.length: df_a 9, df_r 57");
    const std::pair<const char*, double> cases[] = {
        {"absorb(foreign#c.length c.length) small", 2},  {"absorb(c.length c.tw) small", 2},
        {"absorb(c.length c.tw) small dfabsorb", 2},    {"absorb(rep78##c.length) small dfabsorb", 9},
        {"absorb(rep78 c.length#rep78 c.tw) small dfabsorb", 10}, {"absorb(foreign rep78 rep78#c.length) small dfabsorb", 10}};
    for (const auto& [o, dfa] : cases) {
      rc = rcOf(std::string("ivregress 2sls price weight (mpg = turn displacement), ") + o, s);
      w2check(rc == "0" && eNum(s, "df_a") == dfa, std::string("m15 S2a-34: ") + o + " has df_a " +
                                                     std::to_string(dfa) + ". rc " + rc);
    }
    // two categorical variables: foreign keeps 1, rep78 5 - 1 component, the slope term
    // its 5 levels and no singletons; the columns named as Stata's absorb code names them
    const auto dfE = s.eval.resolveEMatrix("dfabsorb");
    w2check(matrixClose(s, "dfabsorb", 1, {1, 4, 5}, 0).empty() && matrixClose(s, "ksingle", 1, {0, 0, 0}, 0).empty() &&
                dfE && dfE->colnames == std::vector<std::string>{"foreign", "rep78", "length_rep78"},
            "m15 S2a-34: absorb(foreign rep78 rep78#c.length) dfabsorb posts df (1, 4, 5)");
    rc = rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(foreign rep78#c.length) small dfabsorb", s);
    w2check(rc.find("not implemented") != std::string::npos,
            "m15 S2a-34: dfabsorb with rep78 absorbed only through a slope term is refused by name. Got " + rc);
    rc = rcOf("ivregress 2sls price weight c.length (mpg = turn displacement), small", s);
    const auto VX = s.eval.resolveEMatrix("V");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = turn displacement), absorb(c.length c.tw) small dfabsorb", s);
    const auto VA = s.eval.resolveEMatrix("V");
    const auto kA = s.eval.resolveEMatrix("kabsorb");
    w2check(rc == "0/0" && VX && VA && rel(VA->data[0][0], VX->data[0][0] * 70.0 / 69.0, 1e-10) &&
                eNum(s, "df_r") == 69 && kA && kA->colnames == std::vector<std::string>{"c_length", "tw"},
            "m15 S2a-34: absorb(c.length c.tw) dfabsorb has df_r 69, V the c.length fit's times 70/69. rc " + rc);
  }
  // S2a-35 (review 3, LOW-1): jackknife's n() substitutes its locals and globals and
  // keeps a bare r()/e() beside them for each replicate (n(r(N)*`k'/2) with k = 2 is
  // the default jackknife: V the _b one of S2a-23, 312474.26264207676).
  // S2a-36: a variable of the user's named like the r-class sample marker is left alone.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("local k 2", s);
    (void)rcOf("global g 1", s);
    for (const std::string n : {"r(N)*`k'/2", "r(N)*$g"}) {
      const std::string rc = rcOf("jackknife m=r(mean), n(" + n + ") nodots: summarize price if foreign", s);
      const std::string v = matrixClose(s, "V", 1, {312474.26264207676}, 1e-9);
      w2check(rc == "0" && v.empty() && eNum(s, "N") == 22 &&
                  eStr(s, "nfunction") == (n[5] == '`' ? "r(N)*2/2" : "r(N)*1"),
              "m15 S2a-35: n(" + n + ") keeps r(N) for each replicate. rc " + rc + " " + v);
    }
    (void)rcOf("gen byte __piet_jk_touse = 1", s);
    const std::string rc = rcOf("jackknife m=r(mean), nodots: summarize price if foreign", s);
    w2check(rc == "0" && eNum(s, "N") == 22 && matrixClose(s, "V", 1, {312474.26264207676}, 1e-9).empty(),
            "m15 S2a-36: a user variable __piet_jk_touse does not stop the r-class jackknife. rc " + rc);
  }
  // S2a-37 (review 3, LOW-2): ivregress gmm's cluster count is checked against the
  // terms of its exogenous and instrument lists and the constant, omitted (o.) and base
  // (b.) terms included (ivregress_gmm's insufficient-clusters rule).
  // S2a-38: liml omits an exogenous regressor collinear with an earlier one, as 2sls
  // does (o.w2; kappa and b the fit without w2, S2a-27's kappa 1.0067869523729984).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("gen c4 = mod(_n,4)", s);
    (void)rcOf("gen c5 = mod(_n,5)", s);
    (void)rcOf("gen c6 = mod(_n,6)", s);
    (void)rcOf("gen c13 = mod(_n,13)", s);
    (void)rcOf("gen c14 = mod(_n,14)", s);
    (void)rcOf("gen l2 = length", s);
    const std::pair<const char*, const char*> cases[] = {
        {"price weight (mpg = length turn l2), wmatrix(cluster c4)", "498"},
        {"price weight i.foreign (mpg = length turn), wmatrix(cluster c5)", "498"},
        {"price weight (mpg = length turn) if c4 < 3, wmatrix(cluster c4)", "498"},
        {"price weight i.foreign (mpg = length turn), wmatrix(cluster c6)", "0"},
        {"price weight (mpg = length turn l2), wmatrix(cluster c5)", "0"},
        // round 6: i.foreign#i.rep78 lists all 10 level pairs (bank 50213eac's fvexpand),
        // its base and two empty cells too: 1 + 10 + 2 + 1 = 14 terms
        {"price weight i.foreign#i.rep78 (mpg = length turn), wmatrix(cluster c13)", "498"},
        {"price weight i.foreign#i.rep78 (mpg = length turn), wmatrix(cluster c14)", "0"}};
    for (const auto& [c, want] : cases) {
      const std::string rc = rcOf(std::string("ivregress gmm ") + c, s);
      w2check(rc.rfind(want, 0) == 0, std::string("m15 S2a-37: gmm ") + c + " is r(" + want + "). Got " + rc);
    }
    (void)rcOf("gen w2 = weight", s);
    std::string rc = rcOf("ivregress liml price weight w2 (mpg = length turn)", s);
    const auto b = s.eval.resolveEMatrix("b");
    w2check(rc == "0" && b && b->colnames.size() == 4 && b->colnames[2] == "o.w2" && b->data[0][2] == 0.0 &&
                rel(eNum(s, "kappa"), 1.0067869523729984, 1e-12) && eStr(s, "exogr") == "weight o.w2",
            "m15 S2a-38: liml omits w2 = weight. rc " + rc);
  }
  // S2a-39 (round 6): with absorb(), ivregress runs its own collinearity check on the
  // variables as given and counts the instruments before anything is projected
  // (ivregress_2sls: ivregress_check2collin, the r(481) check, then ivregress_absorb): an
  // instrument collinear with an exogenous regressor leaves the list, one collinear with
  // an earlier instrument stays as o.name, an exogenous regressor equal to the
  // instrumented one is o.name, and an instrument the absorbed factor alone takes (after
  // the count) is the rank-deficient fit Stata goes on to, refused by name.
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    for (const char* c : {"gen l2 = weight", "gen m2 = mpg", "gen t2 = turn", "gen r2 = 3*rep78"}) (void)rcOf(c, s);
    std::string rc = rcOf("ivregress 2sls price weight (mpg = length), absorb(rep78)", s);
    const auto b0 = s.eval.resolveEMatrix("b");
    rc += "/" + rcOf("ivregress 2sls price weight (mpg = length l2), absorb(rep78)", s);
    const auto b1 = s.eval.resolveEMatrix("b");
    w2check(rc == "0/0" && b0 && b1 && rel(b1->data[0][0], b0->data[0][0], 1e-12) && eStr(s, "insts") == "weight length",
            "m15 S2a-39: l2 = weight leaves the instrument list before absorb(). rc " + rc + " insts " + eStr(s, "insts"));
    rc = rcOf("ivregress 2sls price weight m2 (mpg = length turn), absorb(rep78)", s);
    w2check(rc == "0" && eStr(s, "exogr") == "weight o.m2",
            "m15 S2a-39: m2 = mpg is o.m2 before absorb(). rc " + rc + " exogr " + eStr(s, "exogr"));
    rc = rcOf("ivregress 2sls price weight (mpg = length turn t2), absorb(rep78)", s);
    w2check(rc == "0" && eStr(s, "insts") == "weight length turn o.t2",
            "m15 S2a-39: t2 = turn is o.t2. rc " + rc + " insts " + eStr(s, "insts"));
    rc = rcOf("ivregress 2sls price weight (mpg = l2), absorb(rep78)", s);
    w2check(rc.rfind("481", 0) == 0, "m15 S2a-39: (mpg = l2) is under-identified before absorb(), r(481). Got " + rc);
    rc = rcOf("ivregress 2sls price weight (mpg = r2), absorb(rep78)", s);
    w2check(rc.find("does not implement") != std::string::npos,
            "m15 S2a-39: an instrument absorb(rep78) takes after the count is refused by name. Got " + rc);
  }

  fs::remove_all(workdir, ec);
}
