// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// m15 S6c -- selftest arms for `gmm` (estimation/nonlinear_estimation.cpp): the
// vce(bootstrap) form and the by-prefixed form, on tests/validate/auto.hbin
// (Stata's auto.dta).
//
// Oracle: the PIET-vs-Stata truth bank (StataBE 19.5, 2026-11-10), cells
// e773dd582334d486 (`gmm ..., instruments(...) vce(bootstrap, reps(20))` after
// `set seed 20261110`) and c97ea4406ea2a0cf (`bysort foreign: gmm ...`); the
// numbers are the cells' %21x records. gmm is an iterative estimator, so the
// numbers are pinned at the T3 tier of tests/eval/TOLERANCE.md (1e-7 relative,
// matrices against their largest element). The pre-S6c build refused both forms
// (vce(bootstrap) "not implemented for gmm"; by: "not supported yet").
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
#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace {

using ojson = nlohmann::ordered_json;
namespace fs = std::filesystem;

const char* const kModel =
    "gmm (price - {xb:mpg weight} - {b0}), instruments(mpg weight gear_ratio turn)";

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

// A Stata %21x literal (+1.hhhhhhhhhhhhhX+eee) as a double.
double hx(const char* s) {
  const double sign = s[0] == '-' ? -1.0 : 1.0;
  const char* p = s + 1;
  double frac = 0, scale = 1.0 / 16.0;
  for (const char* q = p + 2; *q != 'X'; ++q) {
    frac += ((*q >= '0' && *q <= '9') ? *q - '0' : *q - 'a' + 10) * scale;
    scale /= 16.0;
  }
  const int ex = static_cast<int>(std::strtol(std::strchr(s, 'X') + 1, nullptr, 16));
  return sign * std::ldexp(static_cast<double>(p[0] - '0') + frac, ex);
}

std::string g17(double v) {
  char b[64];
  std::snprintf(b, sizeof b, "%.17g", v);
  return b;
}

// Every element of e(name) against `want` (row-major), each within 1e-7 of the
// largest |want| element. "" when they agree.
std::string matrixT3(piet::SessionState& s, const char* name, size_t rows,
                     const std::vector<const char*>& want) {
  const auto m = s.eval.resolveEMatrix(name);
  if (!m) return std::string("e(") + name + ") absent";
  double scale = 0;
  for (const char* w : want) scale = std::fmax(scale, std::fabs(hx(w)));
  const size_t cols = want.size() / rows;
  for (size_t i = 0; i < rows; ++i)
    for (size_t j = 0; j < cols; ++j) {
      const double w = hx(want[i * cols + j]);
      const double g = i < m->data.size() && j < m->data[i].size() ? m->data[i][j] : std::nan("");
      if (!(std::fabs(g - w) <= 1e-7 * scale))
        return std::string(name) + "[" + std::to_string(i + 1) + "," + std::to_string(j + 1) + "] " +
               g17(g) + " want " + g17(w);
    }
  return "";
}

// r(table)'s row `row` (1-based) against `want`, each element within 1e-7 of its
// own |want| (so a small standard error is seen at its own scale). "" when they agree.
std::string rtableRowT3(piet::SessionState& s, size_t row, const std::vector<const char*>& want) {
  const auto* tbl = s.eval.findClassMatrix('r', "table");
  if (tbl == nullptr || tbl->data.size() < row) return "r(table) absent";
  for (size_t j = 0; j < want.size(); ++j) {
    const double w = hx(want[j]);
    const double g = j < tbl->data[row - 1].size() ? tbl->data[row - 1][j] : std::nan("");
    if (!(std::fabs(g - w) <= 1e-7 * std::fabs(w)))
      return "r(table)[" + std::to_string(row) + "," + std::to_string(j + 1) + "] " + g17(g) + " want " + g17(w);
  }
  return "";
}

// The blocks of a dispatched line (an empty array when it threw).
ojson blocksOf(const std::string& cmd, piet::SessionState& s) {
  try {
    const ojson b = piet::dispatch(cmd, s);
    return b.is_array() ? b : ojson::array({b});
  } catch (const std::exception&) {
    return ojson::array();
  }
}

std::string eStr(piet::SessionState& s, const char* name) {
  return s.eval.eStrings.get(name, std::string());
}

double eNum(piet::SessionState& s, const char* name) {
  const double* p = s.eval.eScalars.find(name);
  return p != nullptr ? *p : std::nan("");
}

}  // namespace

void testM15S6cGmm() {
  std::printf("[selftest] --- m15 S6c: gmm vce(bootstrap) and by: (bank e773dd58, c97ea440) ---\n");
  const std::string autoFix = selftestValidateDir() + "/auto.hbin";
  if (!std::ifstream(cecon::to_native_path(autoFix)).good()) {
    w2skip("m15 S6c gmm arms (need tests/validate/auto.hbin)", "fixture not found at " + autoFix);
    return;
  }
  std::error_code ec;
  const std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15_s6c_gmm").u8string();
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);

  // S6c-1 (bank e773dd582334d486): vce(bootstrap, reps(20)) is bootstrap's
  // `_b` over Stata's draws, posted under gmm's e().
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("set seed 20261110", s);
    const std::string line = std::string(kModel) + " vce(bootstrap, reps(20))";
    const std::string rc = rcOf(line, s);
    const std::string v = rc == "0" ? matrixT3(s, "V", 3,
                                                {"+1.ba79eedb6724aX+00d", "+1.720f97070f167X+006",
                                                 "-1.1cd37a02ecd94X+013", "+1.720f97070f167X+006",
                                                 "+1.94bc20010b6d0X-001", "-1.0c0491b29f86eX+00c",
                                                 "-1.1cd37a02ecd94X+013", "-1.0c0491b29f86eX+00c",
                                                 "+1.81ef36ff6b143X+018"})
                                    : "rc " + rc;
    w2check(v.empty(),
            "m15 S6c-1: `" + line + "` after `set seed 20261110` is rc 0 with e(V) the bootstrap "
            "covariance of Stata's 20 replicates (bank e773dd582334d486, T3). " + v);
    // Each coefficient's bootstrap std. err. at its own scale (mpg 118.99, weight
    // 0.889, _cons 5029.2; not gmm's robust 86.37 for mpg).
    const std::string se = rtableRowT3(s, 2, {"+1.dbf86f30d31aaX+006", "+1.c7380a0dfa783X-001",
                                              "+1.3a52cbe93c05bX+00c"});
    w2check(se.empty(),
            "m15 S6c-1: r(table) row se is the bootstrap std. err. of mpg, weight and _cons "
            "(bank e773dd582334d486, each within 1e-7 of itself). " + se);
    const bool macros =
        eStr(s, "cmd") == "gmm" && eStr(s, "vce") == "bootstrap" && eStr(s, "vcetype") == "Bootstrap" &&
        eStr(s, "prefix") == "bootstrap" && eStr(s, "cmdline") == line &&
        eStr(s, "command") == std::string(kModel) + " " && eStr(s, "scorevers") == "version 14:" &&
        eNum(s, "version") == 14 && eNum(s, "N_reps") == 20 && eNum(s, "N") == 74 &&
        !eStr(s, "seed").empty() && eStr(s, "seed") == eStr(s, "rngstate");
    w2check(macros,
            "m15 S6c-1: e(cmd) gmm, e(vce) bootstrap, e(vcetype) Bootstrap, e(prefix) bootstrap, "
            "e(cmdline) as typed, e(command) without vce(), e(version) 14, e(scorevers) "
            "\"version 14:\", e(N_reps) 20, e(seed) = e(rngstate). Got cmdline `" + eStr(s, "cmdline") +
                "` command `" + eStr(s, "command") + "` version " + g17(eNum(s, "version")));
    const auto W = s.eval.resolveEMatrix("W");
    const auto S = s.eval.resolveEMatrix("S");
    w2check(W && W->data.size() == 5 && S && S->data.size() == 5,
            "m15 S6c-1: the full-sample fit's e(W) and e(S) (5 x 5) stay in e()");
  }

  // S6c-2 (bank c97ea4406ea2a0cf): `bysort foreign: gmm` leaves the Foreign
  // group's fit, e(cmdline) without the prefix, e(scoreby) "by foreign:".
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    const std::string rc = rcOf(std::string("bysort foreign: ") + kModel, s);
    const std::string b =
        rc == "0" ? matrixT3(s, "b", 1,
                             {"-1.136fc367c8bafX+004", "+1.5ba24ff3b5ad4X+002", "-1.61c58cfb9517fX+00c"})
                  : "rc " + rc;
    w2check(b.empty() && eNum(s, "N") == 22,
            "m15 S6c-2: `bysort foreign: gmm ...` is rc 0 and leaves the Foreign group's fit: e(N) 22, "
            "e(b) Stata's (bank c97ea4406ea2a0cf, T3). " + b);
    w2check(eStr(s, "cmdline") == kModel && eStr(s, "scoreby") == "by foreign:",
            "m15 S6c-2: e(cmdline) is the gmm line as typed and e(scoreby) \"by foreign:\". Got `" +
                eStr(s, "cmdline") + "` / `" + eStr(s, "scoreby") + "`");
    // The Foreign group's robust std. errs., each at its own scale (mpg 48.46,
    // weight 0.607, /b0 2533.4).
    const std::string se = rtableRowT3(s, 2, {"+1.83b3bbffdc5deX+005", "+1.36acdfc805cfbX-001",
                                              "+1.3caca36e75a24X+00b"});
    w2check(se.empty(),
            "m15 S6c-2: r(table) row se is the Foreign group's robust std. err. of mpg, weight and "
            "/b0 (bank c97ea4406ea2a0cf, each within 1e-7 of itself). " + se);
  }

  // The arms below have no bank cell; each comment names the Stata rule it pins
  // (Stata's vce parser and its bootstrap prefix, StataNow 19.5).
  const std::string boot5 = std::string(kModel) + " vce(bootstrap, reps(5))";

  // S6c-3: weights cannot be combined with bootstrap estimation: r(101), raised
  // before anything is fitted (the previous e() stays).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("quietly regress price mpg", s);
    const std::string aw = rcOf("gmm (price - {xb:mpg weight} - {b0}) [aw=weight], "
                                "instruments(mpg weight gear_ratio turn) vce(bootstrap, reps(5))", s);
    const std::string fw = rcOf("gmm (price - {xb:mpg weight} - {b0}) [fw=rep78], "
                                "instruments(mpg weight gear_ratio turn) vce(bs, reps(5))", s);
    w2check(aw.rfind("101 ", 0) == 0 && fw.rfind("101 ", 0) == 0 && eStr(s, "cmd") == "regress",
            "m15 S6c-3: [aw=]/[fw=] with vce(bootstrap) is r(101) \"weights not allowed with "
            "bootstrap estimation\" and leaves the previous e() (regress). Got `" + aw + "` / `" + fw +
                "`, e(cmd) " + eStr(s, "cmd"));
  }

  // S6c-4: a by prefix cannot be combined with a resampling vce(): r(190) before
  // any group runs (no group header is shown).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("sort foreign", s);
    const ojson out = blocksOf("by foreign: " + boot5, s);
    std::string rc = "0";
    bool header = false;
    for (const auto& b : out) {
      if (!b.is_object()) continue;
      if (b.value("type", std::string()) == "error") rc = piet::eval::coarseRc(b);
      if (b.value("type", std::string()) == "display" &&
          b.value("text", std::string()).rfind("-> ", 0) == 0)
        header = true;
    }
    const std::string jk = rcOf(std::string("bysort foreign: ") + kModel + " vce(jknife)", s);
    w2check(rc == "190" && !header && jk.rfind("190 ", 0) == 0,
            "m15 S6c-4: `by foreign: gmm ..., vce(bootstrap, ...)` and `bysort foreign: gmm ..., "
            "vce(jknife)` are r(190) with no group run. Got rc " + rc + (header ? " (a group ran)" : "") +
                " / `" + jk + "`");
  }

  // S6c-5: the command's own level() is the bootstrap's level (e(level), the
  // r(table) critical value and interval); a level() suboption that differs from
  // both it and the session level is r(198).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("set seed 20261110", s);
    const std::string rc = rcOf(boot5 + " level(90)", s);
    const auto* tbl = s.eval.findClassMatrix('r', "table");
    const bool okTbl = tbl != nullptr && tbl->data.size() >= 8 && !tbl->data[0].empty();
    const double crit = okTbl ? tbl->data[7][0] : std::nan("");
    const double ll = okTbl ? tbl->data[4][0] : std::nan("");
    const double wantLl = okTbl ? tbl->data[0][0] - 1.6448536269514722 * tbl->data[1][0] : 0;
    w2check(rc == "0" && eNum(s, "level") == 90 && std::fabs(crit - 1.6448536269514722) <= 1e-12 &&
                std::fabs(ll - wantLl) <= 1e-9 * std::fabs(wantLl),
            "m15 S6c-5: `gmm ..., vce(bootstrap, reps(5)) level(90)` posts e(level) 90 and a 90% "
            "r(table) (crit invnormal(.95)). Got rc " + rc + ", e(level) " + g17(eNum(s, "level")) +
                ", crit " + g17(crit) + ", ll " + g17(ll) + " want " + g17(wantLl));
    const std::string clash = rcOf(std::string(kModel) + " vce(bootstrap, reps(5) level(80)) level(90)", s);
    w2check(clash.rfind("198 ", 0) == 0,
            "m15 S6c-5: vce(bootstrap, level(80)) with level(90) is r(198) (the two levels "
            "conflict). Got `" + clash + "`");
  }

  // S6c-6: `bs` and `bstrap` spell bootstrap, and gmm's own `nodots` goes to the
  // prefix: under the same seed each gives the long form's e(V); `boo` is no
  // spelling of it (r(198)).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    auto vOf = [&](const std::string& line, std::string& rc) {
      (void)rcOf("set seed 20261110", s);
      rc = rcOf(line, s);
      const auto m = s.eval.resolveEMatrix("V");
      return m && rc == "0" ? m->data : std::vector<std::vector<double>>();
    };
    std::string rc0, rc1, rc2, rc3;
    const auto vLong = vOf(boot5, rc0);
    const auto vBs = vOf(std::string(kModel) + " vce(bs, reps(5))", rc1);
    const auto vBstrap = vOf(std::string(kModel) + " vce(bstrap, reps(5))", rc2);
    const std::string ndLine = boot5 + " nodots";
    const auto vNodots = vOf(ndLine, rc3);
    const std::string ndCmdline = eStr(s, "cmdline");
    w2check(!vLong.empty() && vBs == vLong && vBstrap == vLong && vNodots == vLong && ndCmdline == ndLine,
            "m15 S6c-6: vce(bs, ...), vce(bstrap, ...) and `vce(bootstrap, ...) nodots` give the "
            "vce(bootstrap, ...) e(V) exactly, e(cmdline) as typed. Got rc " + rc0 + " / " + rc1 + " / " +
                rc2 + " / " + rc3 + ", cmdline `" + ndCmdline + "`");
    const std::string boo = rcOf(std::string(kModel) + " vce(boo, reps(5))", s);
    const std::string plainNodots = rcOf(std::string(kModel) + " nodots", s);
    w2check(boo.rfind("198 ", 0) == 0 && plainNodots.rfind("198 ", 0) == 0,
            "m15 S6c-6: vce(boo) and `nodots` without a resampling vce() are r(198). Got `" + boo +
                "` / `" + plainNodots + "`");
  }

  // S6c-7: gmm posts e(cmdline) only after the whole loop, never with the driver's
  // own `in` range. The second group has no observations, r(2000), which by goes
  // past (vs-stata bank 2eb95e73 / 808b5d9c: groups ending r(2000) and the loop goes
  // on), so the line is rc 0; a last group that ends r(2000) leaves no group's fit:
  // e() is empty but for e(cmdline) (bank 57ce38f7 `bysort rep78: probit`, ec4f8dfb
  // `logit`: `ereturn list` shows e(cmdline) alone). The Domestic group's fit (e(N)
  // 52) must not stay behind under the new e(cmdline) and e(scoreby).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf("sort foreign", s);
    const std::string rc = rcOf("by foreign: gmm (price - {b0}) if foreign==0, instruments(mpg)", s);
    const bool noFit = eStr(s, "cmd").empty() && std::isnan(eNum(s, "N")) &&
                       s.eval.eMatrices.empty() && eStr(s, "scoreby").empty() &&
                       eStr(s, "scorevers").empty();
    w2check(rc == "0" && noFit &&
                eStr(s, "cmdline") == "gmm (price - {b0}) if foreign==0, instruments(mpg)",
            "m15 S6c-7: by goes past the second group's r(2000) (rc 0) and, that group being the "
            "last, leaves e() empty but for e(cmdline) as typed. Got rc `" + rc + "`, e(cmd) `" +
                eStr(s, "cmd") + "`, e(N) " + g17(eNum(s, "N")) + ", e(scoreby) `" + eStr(s, "scoreby") +
                "`, cmdline `" + eStr(s, "cmdline") + "`");
  }

  // S6c-8: after vce(bootstrap) the results are gmm's (e(cmd) gmm), so gmm's
  // predict and estat overid serve them as after a plain fit (Hansen's J of the
  // full-sample fit, vs-stata bank 7a85ec97 J 8.6729901 after the plain fit).
  {
    piet::SessionState s(workdir);
    (void)rcOf("use " + autoFix + ", clear", s);
    (void)rcOf(kModel, s);
    (void)rcOf("predict double plain", s);
    (void)rcOf("set seed 20261110", s);
    const std::string rc = rcOf(boot5, s);
    const std::string pr = rcOf("predict double boot", s);
    const std::string same = rcOf("assert boot == plain", s);
    const std::string ov = rcOf("estat overid", s);
    const double* J = s.eval.rValues.find("J");
    w2check(rc == "0" && pr == "0" && same == "0" && ov == "0" && J != nullptr &&
                std::fabs(*J - 8.6729901288908025) <= 1e-7 * 8.6729901288908025,
            "m15 S6c-8: predict and estat overid run after gmm's vce(bootstrap): the plain fit's "
            "prediction and J 8.6729901. Got rc " + rc + ", predict `" + pr + "`, assert `" + same +
                "`, overid `" + ov + "`");
  }
  fs::remove_all(workdir, ec);
}
