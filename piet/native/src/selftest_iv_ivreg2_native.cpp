// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// m15 S2b: the ivreg2 / xtivreg2 fit computed in PIET (estimation/ivreg2_native.cpp),
// pinned to the 2026-11-10 truth bank (StataBE 19.5 with ivreg2 4.1.12, xtivreg2 1.0.17,
// ranktest 2.0.04). Each arm names the bank cell its numbers come from. Data: auto
// (tests/validate/dta_fixtures/auto_118.dta) and the bundled fatalities sample prepared
// as the bank's cells prepare it.
#include "selftest_feature_cases.h"
#include "selftest_support.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include "estimation/ivreg2_native.h"  // ivreg2StockYogo
#include "io/win_compat.h"
#include "piet/dispatcher.h"
#include "piet/doexec.h"
#include "piet/session_state.h"

namespace {

const double kNaN = std::numeric_limits<double>::quiet_NaN();

void runSrc(piet::SessionState& session, const std::string& src) {
  (void)piet::doexec::executeDoSource(src, session, piet::dispatch);
}

double num(piet::SessionState& session, const std::string& expr) {
  std::string text;
  for (const auto& b : piet::dispatch("display %21.0g " + expr, session)) {
    if (b.is_object() && b.value("type", std::string()) == "display")
      text = b.value("text", std::string());
  }
  const size_t a = text.find_first_not_of(' ');
  if (a == std::string::npos || text.substr(a) == ".") return kNaN;
  char* end = nullptr;
  const double v = std::strtod(text.c_str() + a, &end);
  return end == text.c_str() + a ? kNaN : v;
}

std::string str(piet::SessionState& session, const std::string& expr) {
  std::string text;
  for (const auto& b : piet::dispatch("display \"" + expr + "\"", session)) {
    if (b.is_object() && b.value("type", std::string()) == "display")
      text = b.value("text", std::string());
  }
  return text;
}

bool near(double got, double want, double rtol) {
  return std::fabs(got - want) <= rtol * std::fabs(want);
}

std::string fmt(double v) {
  if (std::isnan(v)) return ".";
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.17g", v);
  return buf;
}

void pin(piet::SessionState& s, const std::string& cell, const std::string& expr, double want,
         double rtol = 1e-8) {
  const double got = num(s, expr);
  w2check(near(got, want, rtol), "ivreg2 native " + cell + ": " + expr + " = " + fmt(want) +
                                     " (got " + fmt(got) + ")");
}

}  // namespace

void testM15Ivreg2Native() {
  std::printf("[selftest] --- m15 S2b: ivreg2 / xtivreg2 computed in PIET (truth-bank pins) ---\n");
  namespace fs = std::filesystem;
  const std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15_ivreg2").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);

  std::string autoDta = std::string(selftestSourceFile());
  const auto pos = autoDta.rfind("/piet/native/src/selftest.cpp");
  autoDta = pos == std::string::npos ? std::string("tests/validate/dta_fixtures/auto_118.dta")
                                     : autoDta.substr(0, pos) + "/tests/validate/dta_fixtures/auto_118.dta";
  if (!std::ifstream(cecon::to_native_path(autoDta)).good()) {
    const char* vd = std::getenv("COBRA_VALIDATE_DIR");
    autoDta = std::string(vd ? std::string(vd) : selftestValidateDir()) + "/dta_fixtures/auto_118.dta";
  }
  if (!std::ifstream(cecon::to_native_path(autoDta)).good()) {
    skip("m15 S2b ivreg2 native (auto arms)", "auto fixture not found at " + autoDta);
  } else {
    piet::SessionState s(workdir + "/auto");
    fs::create_directories(workdir + "/auto", ec);
    const std::string use = "use \"" + autoDta + "\", clear\n";
    // bank 9f8781e6: [aweight=w], the cross products weighted by wf w
    runSrc(s, use + "gen w = 1 + mod(_n,3)\nquietly ivreg2 price weight (mpg = length turn) [aweight=w]\n");
    pin(s, "9f8781e6", "e(cdf)", 0.6139275142827803);
    pin(s, "9f8781e6", "e(j)", 0.8250412382992888);
    pin(s, "9f8781e6", "e(idstat)", 1.2756424025040773);
    pin(s, "9f8781e6", "e(F)", 2.796166534466034);
    pin(s, "9f8781e6", "_b[mpg]", 1653.7627458417094);
    // noid: ivreg2 posts none of the identification statistics (nor redundant()'s),
    // and none of an earlier fit's may stay behind (review 2 M-1)
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), robust redundant(turn)\n"
                    "quietly ivreg2 price weight (mpg = length turn), noid robust redundant(turn)\n"
                    "capture confirm matrix e(ccev)\nscalar ccrc = _rc\n"
                    "capture confirm matrix e(cdev)\nscalar cdrc = _rc\n");
    for (const char* nm : {"idstat", "iddf", "idp", "cd", "widstat", "cdf", "rkf", "redstat", "redp", "reddf"})
      w2check(std::isnan(num(s, std::string("e(") + nm + ")")), std::string("ivreg2 noid: e(") + nm + ") not posted");
    pin(s, "noid", "ccrc", 111);
    pin(s, "noid", "cdrc", 111);
    w2check(str(s, "`e(redlist)'").empty(), "ivreg2 noid: e(redlist) not posted");
    pin(s, "noid (fit unchanged)", "e(j)", 0.7048414799246501);
    // a duplicated endogenous regressor: ivreg2 drops the duplicate (its warning, e(dups))
    // before it counts instruments, and fits as without it (review 2 L-1: rc 1
    // "Xhat'Xhat not positive-definite"; `(mpg mpg = length)` r(481) before the sweep)
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn)\nscalar d1 = _b[mpg]\n"
                    "quietly ivreg2 price weight (mpg = length)\nscalar d2 = _b[mpg]\n"
                    "capture ivreg2 price weight (mpg mpg = length turn)\nscalar d3 = _rc\n");
    pin(s, "dup endog", "d3", 0);
    pin(s, "dup endog", "_b[mpg] / d1", 1.0, 1e-12);
    w2check(str(s, "`e(dups)' | `e(instd)' | `e(instd0)'") == "mpg | mpg mpg | mpg",
            "ivreg2 (mpg mpg = ...): e(dups) mpg, e(instd) as typed, e(instd0) deduplicated");
    runSrc(s, use + "capture ivreg2 price weight (mpg mpg = length)\nscalar d4 = _rc\n");
    pin(s, "dup endog, exactly identified after the sweep", "d4", 0);
    pin(s, "dup endog, exactly identified after the sweep", "_b[mpg] / d2", 1.0, 1e-12);
    runSrc(s, use + "capture ivreg2 price weight (mpg turn = length)\nscalar d5 = _rc\n");
    pin(s, "under-identified", "d5", 481);
    // savefirst under aweights: the stored first stage keeps its weighted fit but posts
    // neither e(wtype) nor e(wexp), as ivreg2's posting of a first stage has none
    // (review 2 L-4)
    runSrc(s, use + "gen w = 1 + mod(_n,3)\nquietly ivreg2 price weight (mpg = length turn) [aw=w], savefirst\n"
                    "quietly estimates restore _ivreg2_mpg\n");
    w2check(str(s, "[`e(wtype)'][`e(wexp)'][`e(model)']") == "[][][first]",
            "ivreg2 savefirst [aw]: no e(wtype) / e(wexp) on the stored first stage");
    // bank 4c6ea412: two-step efficient GMM on the heteroskedastic S
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), gmm2s robust\n");
    pin(s, "4c6ea412", "_b[mpg]", 1464.9274882810626);
    pin(s, "4c6ea412", "e(j)", 0.7048414799246501);
    pin(s, "4c6ea412", "e(rkf)", 0.7922455622805619);
    pin(s, "4c6ea412", "e(idstat)", 1.2988186372186707);
    w2check(str(s, "`e(hacsubtitleB)'") == "Estimates efficient for arbitrary heteroskedasticity",
            "ivreg2 native 4c6ea412: e(hacsubtitleB)");
    // bank 133814d6: LIML's k is the smallest root
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), liml\n");
    pin(s, "133814d6", "e(lambda)", 1.0067869523723696);
    pin(s, "133814d6", "_b[mpg]", 1858.0061959105733);
    pin(s, "133814d6", "e(j)", 0.49884881242681967);
    // bank c180566a / 14102e58: the C statistics of orthog() and endog()
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), orthog(turn)\n");
    pin(s, "c180566a", "e(cstat)", 0.6167352087281673);
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), endog(mpg)\n");
    pin(s, "14102e58", "e(estat)", 9.34600233306727);
    // bank 8ffe4d07: saverf stores the reduced form under the prefix
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), saverf saverfp(rf_)\n");
    w2check(str(s, "`e(rfeq)'") == "rf_price" && str(s, "`e(cmd)'") == "ivreg2",
            "ivreg2 native 8ffe4d07: e(rfeq) rf_price on the parent's e()");
    runSrc(s, "capture estimates restore rf_price\nlocal rr = _rc\n");
    w2check(s.eval.locals.get("rr", "?") == "0" && str(s, "`e(model)'") == "rf",
            "ivreg2 native 8ffe4d07: estimates restore rf_price is the reduced form");
    // bank 5c952cd3: a bare level is refused
    runSrc(s, use + "capture ivreg2 price weight (mpg = length turn), l\nlocal rl = _rc\n");
    w2check(s.eval.locals.get("rl", "?") == "198", "ivreg2 native 5c952cd3: bare `l` is r(198)");
    // bank 45f5a010: a string regressor; ivreg2's collinearity sweep drops every term
    // swept with it and reclassifies the endogenous mpg
    runSrc(s, use + "quietly ivreg2 price make (mpg = length turn)\n");
    w2check(str(s, "`e(collin)'") == "mpg make length turn" && str(s, "`e(ecollin)'") == "mpg" &&
                str(s, "`e(inexog0)'") == "o.mpg o.make" && str(s, "`e(model)'") == "ols",
            "ivreg2 native 45f5a010: collin/ecollin/inexog0/model");
    pin(s, "45f5a010", "e(rss)", 635065396.1216216);
    pin(s, "45f5a010", "e(rmse)", 2929.499071932665);
    // the Stock-Yogo critical values under the Cragg-Donald F: K1=1, L1=2 lists the four
    // 2SLS size rows (bank 90ebbf32 / 4037be38: 19.93 11.59 8.75 7.25), L1=1 16.38 ...
    // 5.53 (bank, `xtivreg2 ... (beertax = spirits drinkage)` family), LIML its size
    // rows, Fuller its relative / maximum bias rows, kclass none (`<not available>`)
    {
      auto sy = [](const std::string& model, bool ful, int k2, int ne) {
        std::string s;
        for (const auto& [l, v] : piet::handlers::ivreg2StockYogo(model, ful, k2, ne)) {
          char b[32];
          std::snprintf(b, sizeof(b), "%.2f", v);
          s += l + "=" + b + ";";
        }
        return s;
      };
      w2check(sy("iv", false, 2, 1) == "10% maximal IV size=19.93;15% maximal IV size=11.59;20% maximal IV size=8.75;"
                                       "25% maximal IV size=7.25;",
              "Stock-Yogo iv K1=1 L1=2 (bank 90ebbf32)");
      w2check(sy("gmm2s", false, 1, 1) == "10% maximal IV size=16.38;15% maximal IV size=8.96;20% maximal IV size=6.66;"
                                          "25% maximal IV size=5.53;",
              "Stock-Yogo gmm2s K1=1 L1=1");
      w2check(sy("iv", false, 5, 3).rfind(" 5% maximal IV relative bias=9.53;10% maximal IV relative bias=6.61;", 0) == 0,
              "Stock-Yogo iv K1=3 L1=5: relative bias rows, no size rows for K1=3");
      w2check(sy("liml", false, 3, 2) == "10% maximal LIML size=5.44;15% maximal LIML size=3.81;20% maximal LIML "
                                         "size=3.32;25% maximal LIML size=3.09;",
              "Stock-Yogo liml K1=2 L1=3");
      w2check(sy("liml", true, 100, 2).find("30% Fuller maximum bias=1.37;") != std::string::npos,
              "Stock-Yogo Fuller K1=2 L1=100");
      w2check(sy("kclass", false, 2, 1).empty() && sy("iv", false, 101, 1).empty(),
              "Stock-Yogo: kclass and L1 > 100 have none");
    }
    // a duplicated or collinear regressor reaches ivreg2's own sweep (the engine's
    // sample fit no longer stops it): the duplicate is dropped (e(dups)), the collinear
    // term swept (e(collin)), the fit is the one without them; a collinear term's own
    // missing value still leaves the sample
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length)\nscalar wb = _b[mpg]\n"
                    "quietly ivreg2 price weight weight (mpg = length)\n");
    w2check(str(s, "`e(dups)'") == "weight" && num(s, "e(N)") == 74,
            "ivreg2 native: `weight weight` runs with e(dups) weight");
    pin(s, "duplicate regressor", "_b[mpg] / wb", 1.0, 1e-12);
    runSrc(s, use + "quietly generate w2 = 2*weight\nquietly replace w2 = . in 3\n"
                    "quietly ivreg2 price weight w2 (mpg = length)\n");
    w2check(str(s, "`e(collin)'") == "w2" && num(s, "e(N)") == 73,
            "ivreg2 native: a collinear regressor is swept (e(collin) w2), its missing row out of e(N)");
    // kclass(0) is the option's default: 2SLS; with liml it is LIML (bank 133814d6)
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn)\nscalar b2s = _b[mpg]\n"
                    "quietly ivreg2 price weight (mpg = length turn), kclass(0)\n");
    pin(s, "kclass(0) = 2SLS", "_b[mpg] - b2s + 1", 1.0, 1e-12);
    w2check(str(s, "`e(model)'") == "iv", "ivreg2 native: kclass(0) posts e(model) iv");
    runSrc(s, use + "quietly ivreg2 price weight (mpg = length turn), kclass(0) liml\n");
    pin(s, "133814d6 (kclass(0) liml)", "e(lambda)", 1.0067869523723696);
    // fuller(#) beyond N - L: ivreg2's r(3351)
    runSrc(s, use + "quietly regress price weight if foreign\n"
                    "capture ivreg2 price weight (mpg = length turn), fuller(1000)\nlocal rf = _rc\n"
                    "quietly count if e(sample)\nscalar nes = r(N)\n");
    w2check(s.eval.locals.get("rf", "?") == "3351", "ivreg2 native: fuller(1000) > N-L is r(3351)");
    // a refused ivreg2 leaves the previous results active, e(sample) included
    w2check(str(s, "`e(cmd)'") == "regress", "ivreg2 native: a refusal leaves e() as it was");
    pin(s, "refusal keeps e(sample)", "nes", 22, 0);
    // integer options: dofminus(1.5) as syntax refuses it (bank a52b48cf's rule)
    runSrc(s, use + "capture ivreg2 price weight (mpg = length turn), dofminus(1.5)\nlocal rd = _rc\n");
    w2check(s.eval.locals.get("rd", "?") == "198", "ivreg2 native: dofminus(1.5) is r(198)");
    // a factor variable with noninteger levels: r(452) (bank 29662ae5's message)
    runSrc(s, use + "gen double hw = weight/7\n"
                    "capture ivreg2 price i.hw (mpg = length turn)\nlocal rn = _rc\n");
    w2check(s.eval.locals.get("rn", "?") == "452", "ivreg2 native: i. on noninteger levels is r(452)");
    // e(wexp) is the expression as typed
    runSrc(s, use + "gen w = 1 + mod(_n,3)\nquietly ivreg2 price weight (mpg = length turn) [aw=1/w]\n");
    w2check(str(s, "`e(wexp)'") == "=1/w", "ivreg2 native: e(wexp) =1/w for [aw=1/w]");
    // an interaction is the product column: c.weight#c.weight under fweights equals the
    // named square
    runSrc(s, use + "gen w = 1 + mod(_n,3)\ngen double w2 = weight*weight\n"
                    "quietly ivreg2 price w2 (mpg = length turn) [fw=w], gmm2s robust\n"
                    "scalar bn = _b[mpg]\nscalar sn = _se[mpg]\n"
                    "quietly ivreg2 price c.weight#c.weight (mpg = length turn) [fw=w], gmm2s robust\n");
    pin(s, "c.x#c.x = named square", "_b[mpg] - bn + 1", 1.0, 1e-9);
    pin(s, "c.x#c.x = named square", "_se[mpg] / sn", 1.0, 1e-9);
    w2check(str(s, "`e(model)'") == "gmm2s" && str(s, "`e(wtype)'") == "fweight",
            "ivreg2 native: an interaction keeps gmm2s and the fweights");
    // bw(auto): Newey-West (1994) on the 2SLS residuals times the instruments' sum
    // (values recomputed independently from the formula: Bartlett 16, QS 17.18135...)
    runSrc(s, use + "gen t = _n\ntsset t\n"
                    "quietly ivreg2 price weight (mpg = length turn), bw(auto) robust\n");
    pin(s, "bw(auto) Bartlett", "e(bw)", 16, 0);
    w2check(str(s, "`e(bwchoice)'") == "Automatic bw selection according to Newey-West (1994)",
            "ivreg2 native: e(bwchoice) under bw(auto)");
    runSrc(s, "quietly ivreg2 price weight (mpg = length turn), bw(auto) robust kernel(qs)\n");
    pin(s, "bw(auto) QS", "e(bw)", 17.181354915356177, 1e-9);
    runSrc(s, "capture ivreg2 price weight (mpg = length turn), bw(100)\nlocal rt = _rc\n"
              "xtset foreign t\ncapture ivreg2 price weight (mpg = length turn), bw(auto)\nlocal rp = _rc\n");
    w2check(s.eval.locals.get("rt", "?") == "198" && s.eval.locals.get("rp", "?") == "198",
            "ivreg2 native: bw beyond the time span and bw(auto) on panel data are r(198)");
    // bank 57a8a183: official xtivreg replays only its own results (r(301)), and the
    // vce prefix parser leaves s(before)
    runSrc(s, use + "capture xtivreg , zzabbrprobe\nlocal rx = _rc\nlocal sb `\"`s(before)'\"'\n");
    w2check(s.eval.locals.get("rx", "?") == "301", "xtivreg 57a8a183: a replay without xtivreg results is r(301)");
    w2check(s.eval.locals.get("sb", "?") ==
                "xtivreg, panel unparfirsteq equal unequalfirsteq noeqlist mark(I) jkopts(eclass)",
            "xtivreg 57a8a183: s(before)");
  }

  {
    piet::SessionState f(workdir + "/fat");
    fs::create_directories(workdir + "/fat", ec);
    const std::string prep =
        "sysuse fatalities, clear\negen sid = group(state)\nxtset sid year\n"
        "gen double frate = fatal/pop*10000\n";
    // bank bc210b40: xtivreg2's first differences
    runSrc(f, prep + "quietly xtivreg2 frate unemp (beertax = spirits drinkage), fd\n");
    pin(f, "bc210b40", "e(N)", 288);
    pin(f, "bc210b40", "_b[D.beertax]", -10.561711438828763);
    pin(f, "bc210b40", "e(j)", 0.31877274596934324);
    pin(f, "bc210b40", "e(F)", 0.7050916393660354);
    // bank 9582fad0: HAC Bartlett bw(2) and its Kleibergen-Paap statistics
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = spirits drinkage), robust bw(2)\n");
    pin(f, "9582fad0", "e(rkf)", 2.39377788153776);
    pin(f, "9582fad0", "e(idstat)", 3.8061197658964887);
    pin(f, "9582fad0", "e(j)", 0.13041431431605044);
    // bank db4a8c00: kiefer, the truncated kernel over the full span; rank tests iid
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = spirits drinkage), kiefer\n");
    pin(f, "db4a8c00", "e(bw)", 7);
    pin(f, "db4a8c00", "e(rkf)", 1.6289351856605239);
    pin(f, "db4a8c00", "e(idstat)", 3.265082020450343);
    // bank 8f2605b0: Driscoll-Kraay
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = spirits drinkage), dkraay(2)\n");
    pin(f, "8f2605b0", "e(j)", 0.9550107766024709);
    pin(f, "8f2605b0", "e(F)", 9.241465578774772);
    w2check(str(f, "`e(vce)'") == "cluster ac bartlett bw=2", "ivreg2 native 8f2605b0: e(vce)");
    // a string cluster variable clusters as its numeric group code does
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = spirits drinkage), cluster(sid) liml\n"
                     "scalar sn = _se[beertax]\n"
                     "quietly ivreg2 frate unemp (beertax = spirits drinkage), cluster(state) liml\n");
    pin(f, "string cluster", "_se[beertax] / sn", 1.0, 1e-12);
    pin(f, "string cluster", "e(N_clust)", 48);
    w2check(str(f, "`e(model)'") == "liml", "ivreg2 native: string cluster keeps liml");
    // the rank tests take ranktest's Bartlett kernel at ivreg2's bandwidth under every
    // kernel (bank 7e23b012 `kernel(qs)`: the bw(3) Bartlett idstat)
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = spirits drinkage), robust bw(3) kernel(par)\n");
    pin(f, "7e23b012 (parzen)", "e(idstat)", 2.8059957390842207);
    pin(f, "7e23b012 (parzen)", "e(rkf)", 1.7591697951061527);
    // kernel with cluster(): only the time variable, or the panel and time variables
    runSrc(f, prep + "capture ivreg2 frate unemp (beertax = spirits drinkage), bw(2) cluster(sid)\n"
                     "local rk = _rc\n");
    w2check(f.eval.locals.get("rk", "?") == "198", "ivreg2 native: bw() with cluster(panel) is r(198)");
    // two-way cluster and kernel: at bw(1) no lag enters, so it is the two-way cluster
    // variance; either order of the two variables
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = spirits drinkage), cluster(sid year)\n"
                     "scalar s2 = _se[beertax]\n"
                     "quietly ivreg2 frate unemp (beertax = spirits drinkage), bw(1) cluster(year sid)\n");
    pin(f, "two-way cluster + kernel at bw(1)", "_se[beertax] / s2", 1.0, 1e-10);
    w2check(str(f, "`e(vce)'") == "robust two-way cluster hac bartlett bw=1" &&
                str(f, "`e(clustvar1)'") == "sid" && str(f, "`e(clustvar2)'") == "year" &&
                str(f, "`e(clustvar)'") == "year sid",
            "ivreg2 native: two-way cluster + kernel e(vce)/clustvar1/clustvar2");
    pin(f, "two-way cluster + kernel", "e(N_clust)", 7);
    // xtivreg2, fe leaves a singleton panel out of the fit but in e(sample) (the rule
    // of bank 1ca50d92 `by breathcode: xtivreg2 ..., fe`: e(N) 154, e(singleton) 1,
    // e(sample) 155); here panel 1 keeps one year
    runSrc(f, prep + "quietly xtivreg2 frate unemp (beertax = spirits drinkage) if sid != 1 | year == 1982, fe\n"
                     "quietly count if e(sample)\nscalar ns = r(N)\n");
    pin(f, "1ca50d92 rule", "e(N)", 329);
    pin(f, "1ca50d92 rule", "e(singleton)", 1);
    pin(f, "1ca50d92 rule", "ns", 330);
    pin(f, "1ca50d92 rule", "e(N_g)", 47);

    // ── xtivreg (official). No bank cell runs its estimators (57a8a183 is the replay
    // rule only); each arm pins an identity with another estimator of the same model,
    // or the value of an independent numpy implementation of xtivreg's formulas
    // (lane scratch m15_S2b/r3/re_check.py, cl_check.py on the same panel, %21.0g export).
    // fe: within 2SLS = xtivreg2, fe small (b and V of the slopes)
    runSrc(f, prep + "quietly xtivreg2 frate unemp (beertax = spirits drinkage), fe small\n"
                     "scalar fb = _b[beertax]\nscalar fv = _se[beertax]^2\nscalar fu = _se[unemp]\n"
                     "quietly xtivreg frate unemp (beertax = spirits drinkage), fe small\n");
    pin(f, "xtivreg fe = xtivreg2 fe small", "_b[beertax] / fb", 1.0, 1e-12);
    pin(f, "xtivreg fe = xtivreg2 fe small", "_se[beertax]^2 / fv", 1.0, 1e-10);
    pin(f, "xtivreg fe = xtivreg2 fe small", "_se[unemp] / fu", 1.0, 1e-10);
    pin(f, "xtivreg fe", "e(df_rz)", 286);
    pin(f, "xtivreg fe", "e(df_m)", 50);
    pin(f, "xtivreg fe", "e(df_a)", 47);
    w2check(str(f, "`e(cmd)' `e(model)' `e(predict)' `e(vce)'") == "xtivreg fe xtivp_1 conventional",
            "xtivreg fe: e(cmd) e(model) e(predict) e(vce)");
    // fe, vce(cluster): the cluster-robust variance of the within regression (numpy)
    runSrc(f, prep + "quietly xtivreg frate unemp (beertax = spirits drinkage), fe vce(cluster sid)\n");
    pin(f, "xtivreg fe cluster (numpy)", "_se[beertax]", 11.630234376929382, 1e-9);
    pin(f, "xtivreg fe cluster (numpy)", "_se[_cons]", 5.2434878004299526, 1e-9);
    pin(f, "xtivreg fe cluster", "e(df_b)", 3);
    // fd: first-differenced 2SLS = xtivreg2, fd small
    runSrc(f, prep + "quietly xtivreg2 frate unemp (beertax = spirits drinkage), fd small\n"
                     "scalar db = _b[D.beertax]\nscalar ds = _se[D.beertax]\n"
                     "quietly xtivreg frate unemp (beertax = spirits drinkage), fd small\n");
    pin(f, "xtivreg fd = xtivreg2 fd small", "_b[D.beertax] / db", 1.0, 1e-12);
    pin(f, "xtivreg fd = xtivreg2 fd small", "_se[D.beertax] / ds", 1.0, 1e-10);
    w2check(str(f, "`e(depvar)' `e(predict)'") == "d.frate xtivp_2", "xtivreg fd: e(depvar) d.frate");
    runSrc(f, prep + "quietly xtivreg frate unemp (beertax = spirits drinkage), fd vce(robust)\n");
    pin(f, "xtivreg fd robust (numpy)", "_se[D.beertax]", 27.75102179783949, 1e-9);
    // an omitted (collinear) regressor reads 0 through _b[] and _se[] as in e(b) / e(V)
    // (Stata's rule; review 2 M-3: the drawn-as-omitted row used to answer `.`)
    runSrc(f, prep + "quietly generate double unemp2 = unemp\n"
                     "quietly ivreg2 frate unemp unemp2 (beertax = spirits drinkage)\n"
                     "scalar m1 = _b[unemp2]\nscalar m2 = _se[unemp2]\nscalar m3 = _b[o.unemp2]\n"
                     "quietly xtivreg frate unemp unemp2 (beertax = spirits drinkage), fe\n"
                     "scalar m4 = _b[unemp2]\nscalar m5 = _se[unemp2]\nscalar m6 = _b[o.unemp2]\n"
                     "quietly xtivreg2 frate unemp unemp2 (beertax = spirits drinkage), fe\n"
                     "scalar m7 = _b[unemp2]\nscalar m8 = _se[unemp2]\n"
                     "quietly xtivreg frate unemp unemp2 (beertax = spirits drinkage), fd\n"
                     "scalar m9 = _b[oD.unemp2]\n");
    for (const char* m : {"m1", "m2", "m3", "m4", "m5", "m6", "m7", "m8", "m9"})
      w2check(num(f, m) == 0.0, std::string("ivreg2/xtivreg omitted term: ") + m + " = 0 (got " + fmt(num(f, m)) + ")");
    w2check(str(f, "`: colnames e(b)'") == "D.beertax D.unemp oD.unemp2 _cons",
            "xtivreg fd: an omitted difference is striped oD.x (got " + str(f, "`: colnames e(b)'") + ")");
    // fd: sigma_u, corr, the R2s, sigma and rho from the LEVEL fit X b + _cons on the
    // differenced sample (xtivreg posts the D. coefficients under the level names and
    // predicts xb from them); values from a do-file computation of the same
    // definitions (lane scratch m15_S2b/review2/fd.do, r4/fd2.do). The differenced
    // fit gave sigma_u .5598, corr -.1715, r2_o .00185 (review 2 H-1).
    runSrc(f, prep + "quietly xtivreg frate unemp (beertax = spirits drinkage), fd\n");
    pin(f, "xtivreg fd level fit", "e(sigma_u)", 5.2297363175, 1e-9);
    pin(f, "xtivreg fd level fit", "e(corr)", -.990909107768, 1e-9);
    pin(f, "xtivreg fd level fit", "e(r2_o)", .122747931048, 1e-9);
    pin(f, "xtivreg fd level fit", "e(r2_b)", .296887626114, 1e-9);
    pin(f, "xtivreg fd level fit", "e(r2_w)", .0409062668369, 1e-9);
    pin(f, "xtivreg fd level fit", "e(sigma_e)", .476528032391, 1e-9);
    pin(f, "xtivreg fd level fit", "e(sigma)", 5.25140180487, 1e-9);
    pin(f, "xtivreg fd level fit", "e(rho)", .991765705241, 1e-9);
    // be: 2SLS on one row of panel means per panel = ivregress 2sls, small on the
    // collapsed means (double copies, as xtivreg's own means are double)
    runSrc(f, prep +
                  "foreach v in unemp beertax spirits drinkage {\n  quietly generate double d_`v' = `v'\n}\n"
                  "quietly xtivreg frate d_unemp (d_beertax = d_spirits d_drinkage), be small\n"
                  "scalar bb = _b[d_beertax]\nscalar bs = _se[d_beertax]\nscalar bf = e(F)\n"
                  "preserve\nquietly collapse (mean) frate d_*, by(sid)\n"
                  "quietly ivregress 2sls frate d_unemp (d_beertax = d_spirits d_drinkage), small\n"
                  "scalar ib = _b[d_beertax]\nscalar is = _se[d_beertax]\nscalar iF = e(F)\nrestore\n");
    // (two implementations on separately computed means: 1.1e-12 apart, inside the
    // closed-form standard 1e-9 of tests/eval/TOLERANCE.md)
    pin(f, "xtivreg be = ivregress small on panel means", "bb / ib", 1.0, 1e-10);
    pin(f, "xtivreg be = ivregress small on panel means", "bs / is", 1.0, 1e-10);
    pin(f, "xtivreg be = ivregress small on panel means", "bf / iF", 1.0, 1e-10);
    runSrc(f, prep + "quietly xtivreg frate unemp (beertax = spirits drinkage), be vce(robust)\n");
    pin(f, "xtivreg be robust (numpy)", "_se[beertax]", 1.7351974937190255, 1e-9);
    // re (G2SLS), balanced: the Swamy-Arora components and the GLS fit (numpy)
    runSrc(f, prep + "quietly xtivreg frate unemp (beertax = spirits drinkage)\n");
    pin(f, "xtivreg g2sls (numpy)", "e(sigma_u)", 0.42030238974307493, 1e-10);
    pin(f, "xtivreg g2sls (numpy)", "e(sigma_e)", 0.7359603809505018, 1e-10);
    pin(f, "xtivreg g2sls (numpy)", "e(chi2)", 0.8677703644181494, 1e-9);
    pin(f, "xtivreg g2sls", "e(Tcon)", 1);
    w2check(str(f, "`e(model)' `e(chi2type)'") == "g2sls Wald", "xtivreg re: e(model) g2sls, chi2type Wald");
    // re, unbalanced (sid 3 after 1985 and sid 7 in 1982 dropped): Swamy-Arora with
    // the trace correction; EC2SLS; nosa with vce(cluster) and small (numpy)
    const std::string ub = prep + "quietly drop if sid==3 & year>1985\nquietly drop if sid==7 & year==1982\n";
    runSrc(f, ub + "quietly xtivreg frate unemp (beertax = spirits drinkage)\n");
    pin(f, "xtivreg g2sls unbalanced (numpy)", "e(sigma_u)", 0.4562872175858778, 1e-10);
    pin(f, "xtivreg g2sls unbalanced (numpy)", "e(sigma_e)", 0.5991851638534883, 1e-10);
    pin(f, "xtivreg g2sls unbalanced (numpy)", "e(chi2)", 0.9085987465623112, 1e-9);
    pin(f, "xtivreg g2sls unbalanced (numpy)", "e(thta_min)", 0.4511462508687534, 1e-10);
    runSrc(f, ub + "quietly xtivreg frate unemp (beertax = spirits drinkage), ec2sls\n");
    pin(f, "xtivreg ec2sls unbalanced (numpy)", "e(chi2)", 2.1769558394721322, 1e-9);
    runSrc(f, ub + "quietly xtivreg frate unemp (beertax = spirits drinkage), nosa vce(cluster sid) small\n");
    pin(f, "xtivreg nosa cluster small (numpy)", "e(sigma_u)", 0.438419986276923, 1e-10);
    pin(f, "xtivreg nosa cluster small (numpy)", "e(F)", 0.11994886409901538, 1e-9);
    pin(f, "xtivreg nosa cluster small", "e(df_r)", 48);
    // savefirst under fweight / iweight: the stored first stage is the weighted
    // regression of the endogenous variable on the instruments (= regress [fw]/[iw]),
    // under the default prefix and under savefprefix()
    runSrc(f, prep + "generate w = 1 + mod(sid,3)\n"
                     "quietly regress beertax spirits drinkage unemp [fw=w]\n"
                     "scalar rb = _b[spirits]\nscalar rs = _se[spirits]\nscalar rr = e(rmse)\n"
                     "quietly ivreg2 frate unemp (beertax = spirits drinkage) [fw=w], savefirst\n"
                     "quietly estimates restore _ivreg2_beertax\n");
    pin(f, "savefirst [fw]", "_b[spirits] / rb", 1.0, 1e-12);
    pin(f, "savefirst [fw]", "_se[spirits] / rs", 1.0, 1e-10);
    pin(f, "savefirst [fw]", "e(rmse) / rr", 1.0, 1e-12);
    pin(f, "savefirst [fw]", "e(N)", 672);
    w2check(str(f, "`e(cmd)' `e(model)' `e(depvar)'") == "ivreg2 first beertax", "savefirst [fw]: e(cmd) model depvar");
    runSrc(f, prep + "generate w = 1 + mod(sid,3)\n"
                     "quietly ivreg2 frate unemp (beertax = spirits drinkage) [iw=w], savefirst savefprefix(s_)\n"
                     "quietly estimates restore s_beertax\n");
    pin(f, "savefirst [iw] savefprefix(s_)", "_b[spirits]", -.045789438916887984, 1e-12);
    pin(f, "savefirst [iw] savefprefix(s_)", "e(N)", 672);
    // an operator's numlist or variable group inside the IV block is spelled out as
    // Stata's varlist expansion does: `L(0/1).spirits` = `spirits L.spirits`,
    // `L.(spirits drinkage)` = `L.spirits L.drinkage`, `L(1/2).x` = `L.x L2.x`
    runSrc(f, prep + "quietly ivreg2 frate (beertax = spirits L.spirits drinkage)\n"
                     "scalar pb = _b[beertax]\nscalar ps = _se[beertax]\n"
                     "quietly ivreg2 frate (beertax = L(0/1).spirits drinkage)\n");
    pin(f, "IV block L(0/1).x", "_b[beertax] / pb", 1.0, 1e-14);
    pin(f, "IV block L(0/1).x", "_se[beertax] / ps", 1.0, 1e-14);
    w2check(str(f, "`e(exexog)'") == "spirits L.spirits drinkage", "IV block L(0/1).x: e(exexog) spelled out");
    runSrc(f, prep + "quietly ivreg2 frate L(0/1).unemp (beertax = L.(spirits drinkage))\n");
    w2check(str(f, "`e(inexog)'|`e(exexog)'") == "unemp L.unemp|L.spirits L.drinkage",
            "IV block L.(a b) and L(0/1).x outside the block");
    runSrc(f, prep + "quietly xtivreg2 frate (beertax = L(1/2).spirits drinkage), fe\n");
    w2check(str(f, "`e(exexog)'") == "L.spirits L2.spirits drinkage", "IV block L(1/2).x under xtivreg2");
    runSrc(f, prep + "capture ivreg2 frate (beertax = spirits) (unemp = drinkage)\nlocal r2b = _rc\n");
    w2check(f.eval.locals.get("r2b", "?") == "198", "a second IV block is still refused");
    // an interaction factor with a variable group: `c.a#c.(b)` = `c.a#c.b` (review 2
    // L-3: "column not found: (spirits)" r(111)); a `##` with a group is refused r(198)
    runSrc(f, prep + "quietly ivreg2 frate unemp (beertax = c.drinkage#c.spirits)\nscalar ib = _b[beertax]\n"
                     "quietly ivreg2 frate unemp (beertax = c.drinkage#c.(spirits))\n"
                     "capture ivreg2 frate unemp (beertax = c.drinkage##c.(spirits))\nlocal r3b = _rc\n");
    pin(f, "IV block c.a#c.(b)", "_b[beertax] / ib", 1.0, 1e-14);
    w2check(f.eval.locals.get("r3b", "?") == "198", "IV block c.a##c.(b): r(198)");
    // the refusals xtivreg makes (its own checks, in its order)
    const std::pair<const char*, const char*> rcs[] = {
        {"xtivreg frate unemp (beertax = spirits drinkage), fe ec2sls", "198"},
        {"xtivreg frate unemp (beertax spirits = drinkage)", "481"},
        {"xtivreg frate unemp beertax", "198"},
        {"xtivreg frate unemp (beertax = spirits drinkage) [aw=unemp]", "101"},
        {"xtivreg frate unemp (beertax = spirits drinkage), vce(cluster year)", "498"},
        {"xtivreg frate unemp (beertax = spirits drinkage), noconstant", "198"},
        {"xtivreg frate unemp (beertax = spirits frate)", "198"},
        // _get_diopts (review 2 L-2): its display options run; noheader is none of
        // them; its exclusive pairs and an invalid format are refused
        {"xtivreg frate unemp (beertax = spirits drinkage), fe vsquish cformat(%9.2f) noci", "0"},
        {"xtivreg frate unemp (beertax = spirits drinkage), fe coefl", "0"},
        {"xtivreg frate unemp (beertax = spirits drinkage), fe noheader", "198"},
        {"xtivreg frate unemp (beertax = spirits drinkage), fe noci nopvalues", "198"},
        {"xtivreg frate unemp (beertax = spirits drinkage), fe cformat(junk)", "7"},
    };
    for (const auto& [line, rc] : rcs) {
      runSrc(f, prep + "capture " + line + "\nlocal rx = _rc\n");
      w2check(f.eval.locals.get("rx", "?") == rc, std::string("xtivreg refusal r(") + rc + "): " + line);
    }
  }
  fs::remove_all(workdir, ec);
}

// m15 S2 integration: the stages ivreg2 / xtivreg2 store (savefirst, saverf, savesfirst,
// the weighted first stage) are postings of b and V (ivreg2's PostFirstRF: ereturn post
// b V, dof()); after `estimates restore` test / lincom read e(b), e(V) and e(df_r) as
// Stata's do, ereturn list and _b[] describe the stage, and predict, which no refit of
// the data in memory reproduces, refuses and writes nothing. No bank cell runs these
// verbs on a restored stage: the expected values are the Wald statistics computed here
// from the stage's own e(b) / e(V), and the stage's coefficients are checked against
// the regression it is (regress on the differenced data for fd, xtreg, fe for fe).
void testM15S2intIvreg2StoredStages() {
  std::printf("[selftest] --- m15 S2 integration: ivreg2 / xtivreg2 stored stages after estimates restore ---\n");
  namespace fs = std::filesystem;
  const std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15_ivreg2_stages").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  // the Wald F of the first two columns of e(b), lincom of their sum, from e(b)/e(V)
  const std::string hand =
      "matrix hb = e(b)\nmatrix hV = e(V)\nmatrix hb2 = hb[1,1..2]\nmatrix hV2 = hV[1..2,1..2]\n"
      "matrix hW = hb2*invsym(hV2)*hb2'\nscalar h_F = hW[1,1]/2\nscalar h_L = hb[1,1]+hb[1,2]\n"
      "scalar h_S = sqrt(hV[1,1]+hV[2,2]+2*hV[1,2])\n";
  auto stage = [&](piet::SessionState& s, const std::string& what, const std::string& a, const std::string& b,
                   double dfr) {
    runSrc(s, hand + "quietly test " + a + " " + b + "\nscalar t_F = r(F)\nscalar t_df = r(df_r)\n"
                     "quietly lincom " + a + " + " + b + "\nscalar l_E = r(estimate)\nscalar l_S = r(se)\n"
                     "scalar l_df = r(df)\n");
    pin(s, what + " test", "t_F / h_F", 1.0, 1e-10);
    pin(s, what + " test", "t_df", dfr);
    pin(s, what + " test", "e(df_r)", dfr);
    pin(s, what + " lincom", "l_E / h_L", 1.0, 1e-10);
    pin(s, what + " lincom", "l_S / h_S", 1.0, 1e-10);
    pin(s, what + " lincom", "l_df", dfr);
    runSrc(s, "capture predict double st_p, xb\nlocal prc = _rc\ncapture confirm variable st_p\nlocal pv = _rc\n");
    w2check(s.eval.locals.get("prc", "?") != "0" && s.eval.locals.get("pv", "?") == "111",
            "ivreg2 stored stage " + what + ": predict refuses and writes nothing (rc " +
                s.eval.locals.get("prc", "?") + ")");
  };
  // `estimates save` / `estimates use` of the active stage: Stata's file carries the
  // whole e(), so after `use` (with another fit in between) every e() the stage posted
  // is back unchanged -- e(cmd), e(model), e(depvar), e(estimates_title), e(k_eq),
  // e(b), e(V), e(S) -- and test / lincom read them again (before: e(V), e(S),
  // e(model), e(k_eq), e(estimates_title) were lost and test refused r(198)). The next
  // fit drops what the stage posted on top of it.
  const std::string ster = workdir + "/rt_stage";
  auto roundTrip = [&](piet::SessionState& s, const std::string& what, const std::string& a,
                       const std::string& b, const std::string& other, double dfr) {
    runSrc(s, "capture matrix drop rt_b rt_V rt_S\n"
              "local rt_m `e(cmd)'|`e(model)'|`e(depvar)'|`e(estimates_title)'|`e(vce)'\n"
              "scalar rt_k = e(k_eq)\nscalar rt_N = e(N)\nmatrix rt_b = e(b)\nmatrix rt_V = e(V)\n"
              "matrix rt_S = e(S)\nquietly test " + a + " " + b + "\nscalar rt_F = r(F)\n"
              "quietly estimates save \"" + ster + "\", replace\nquietly " + other + "\n"
              "quietly estimates use \"" + ster + "\"\n");
    const std::string m0 = s.eval.locals.get("rt_m", "?");
    w2check(str(s, "`e(cmd)'|`e(model)'|`e(depvar)'|`e(estimates_title)'|`e(vce)'") == m0,
            "ivreg2 stored stage " + what + " after estimates use: e(cmd)|e(model)|e(depvar)|"
            "e(estimates_title)|e(vce) " + m0 + " (got " +
                str(s, "`e(cmd)'|`e(model)'|`e(depvar)'|`e(estimates_title)'|`e(vce)'") + ")");
    pin(s, what + " estimates use", "e(k_eq) - rt_k", 0.0, 0.0);
    pin(s, what + " estimates use", "e(N) - rt_N", 0.0, 0.0);
    for (const char* m : {"b", "V", "S"}) {
      // the sum of squared differences, cell by cell (exactly 0: the file keeps every bit)
      runSrc(s, std::string("capture matrix drop rt_n\nmatrix rt_d = vec(e(") + m + ") - rt_" + m +
                    ")\nmatrix rt_n = rt_d' * rt_d\n");
      pin(s, what + " estimates use e(" + m + ")", "el(rt_n,1,1)", 0.0, 0.0);
      w2check(str(s, std::string("`: colfullnames e(") + m + ")'") ==
                  str(s, std::string("`: colfullnames rt_") + m + "'"),
              "ivreg2 stored stage " + what + " after estimates use: e(" + m + ") column names");
    }
    runSrc(s, "quietly test " + a + " " + b + "\nscalar rt_F1 = r(F)\n");
    pin(s, what + " estimates use", "rt_F1 / rt_F", 1.0, 1e-12);
    stage(s, what + " (estimates use)", a, b, dfr);
    if (a[0] != '[') {
      // testparm is the same Wald test; nlcom's ratio and its delta-method se from e(b)/e(V)
      runSrc(s, "quietly testparm " + a + " " + b + "\nscalar rt_T = r(F)\n"
                "quietly nlcom _b[" + a + "]/_b[" + b + "]\nmatrix rt_nb = r(b)\nmatrix rt_nV = r(V)\n"
                "scalar rt_g = _b[" + a + "]/_b[" + b + "]\nscalar rt_d1 = 1/_b[" + b + "]\n"
                "scalar rt_d2 = -_b[" + a + "]/_b[" + b + "]^2\nmatrix rt_V2 = e(V)\n"
                "local rt_i = colnumb(rt_V2, \"" + a + "\")\nlocal rt_j = colnumb(rt_V2, \"" + b + "\")\n"
                "scalar rt_gv = rt_d1^2*rt_V2[`rt_i',`rt_i'] + rt_d2^2*rt_V2[`rt_j',`rt_j'] + "
                "2*rt_d1*rt_d2*rt_V2[`rt_i',`rt_j']\n");
      pin(s, what + " estimates use testparm", "rt_T / rt_F", 1.0, 1e-12);
      pin(s, what + " estimates use nlcom", "rt_nb[1,1] / rt_g", 1.0, 1e-12);
      // (nlcom differentiates numerically, as Stata's does: its variance agrees with the
      // analytic delta method to ~1e-9, not to the last bits)
      pin(s, what + " estimates use nlcom", "rt_nV[1,1] / rt_gv", 1.0, 1e-8);
    }
    runSrc(s, "quietly " + other + "\ncapture confirm matrix e(S)\nlocal rt_src = _rc\n");
    w2check(s.eval.locals.get("rt_src", "?") == "111" && std::isnan(num(s, "e(k_eq)")) &&
                str(s, "`e(estimates_title)'").empty(),
            "ivreg2 stored stage " + what + ": the next fit drops e(S), e(k_eq), e(estimates_title)");
  };

  std::string autoDta = std::string(selftestSourceFile());
  const auto pos = autoDta.rfind("/piet/native/src/selftest.cpp");
  autoDta = pos == std::string::npos ? std::string("tests/validate/dta_fixtures/auto_118.dta")
                                     : autoDta.substr(0, pos) + "/tests/validate/dta_fixtures/auto_118.dta";
  if (!std::ifstream(cecon::to_native_path(autoDta)).good()) {
    const char* vd = std::getenv("COBRA_VALIDATE_DIR");
    autoDta = std::string(vd ? std::string(vd) : selftestValidateDir()) + "/dta_fixtures/auto_118.dta";
  }
  if (!std::ifstream(cecon::to_native_path(autoDta)).good()) {
    skip("m15 S2 integration ivreg2 stored stages (auto arms)", "auto fixture not found at " + autoDta);
  } else {
    piet::SessionState s(workdir + "/auto");
    fs::create_directories(workdir + "/auto", ec);
    const std::string use = "use \"" + autoDta + "\", clear\n";
    // ivreg2's reduced form is regress of the dependent variable on the instruments
    // (b, se and rmse); its stored stages carry their own e() (not the IV fit's)
    runSrc(s, use + "quietly regress price length turn weight\nscalar r_b = _b[length]\nscalar r_s = _se[length]\n"
                     "scalar r_r = e(rmse)\nestimates clear\n"
                     "quietly ivreg2 price weight (mpg = length turn), savefirst saverf savesfirst\n"
                     "quietly estimates restore _ivreg2_price\n");
    pin(s, "rf", "_b[length] / r_b", 1.0, 1e-10);
    pin(s, "rf", "_se[length] / r_s", 1.0, 1e-10);
    pin(s, "rf", "e(rmse) / r_r", 1.0, 1e-10);
    w2check(str(s, "`e(cmd)' `e(model)' `e(depvar)'") == "ivreg2 rf price" && num(s, "colsof(e(b))") == 4.0,
            "ivreg2 stored rf: e(cmd) ivreg2, e(model) rf, e(depvar) price, e(b) 1 x 4");
    stage(s, "ivreg2 rf", "length", "turn", 70);
    roundTrip(s, "ivreg2 rf", "length", "turn", "regress price mpg", 70);
    runSrc(s, "quietly estimates restore _ivreg2_mpg\n");
    w2check(str(s, "`e(cmd)' `e(model)' `e(depvar)'") == "ivreg2 first mpg" && num(s, "colsof(e(b))") == 4.0,
            "ivreg2 stored first stage: e(cmd) ivreg2, e(model) first, e(depvar) mpg, e(b) 1 x 4");
    stage(s, "ivreg2 first", "length", "turn", 70);
    // every stored stage carries e(S) (ivreg2's PostFirstRF: `ereturn matrix S`), the
    // stage's block of the first-stage system's S (before: the unweighted first stage,
    // the engine's own regression, had none)
    runSrc(s, "capture matrix drop f_S\nmatrix f_S = e(S)\n");
    w2check(num(s, "colsof(f_S)") == 4.0 && str(s, "`: colnames f_S'") == "length turn weight _cons",
            "ivreg2 stored first stage: e(S) 4 x 4 on length turn weight _cons (got " +
                str(s, "`: colnames f_S'") + ")");
    roundTrip(s, "ivreg2 first", "length", "turn", "regress price mpg", 70);
    // the stored system is posted with dof() too: e(df_r) (its table shows t statistics)
    runSrc(s, "quietly estimates restore _ivreg2_sfirst_price\n");
    w2check(str(s, "`e(model)'") == "sfirst" && num(s, "colsof(e(b))") == 8.0, "ivreg2 stored sfirst: model, e(b) 1 x 8");
    runSrc(s, "capture matrix drop rt_n\nmatrix sS = e(S)\nlocal c0 = colnumb(sS, \"mpg:length\")\n"
              "matrix sS1 = sS[`c0'..`c0'+3, `c0'..`c0'+3]\nmatrix rt_d = vec(sS1 - f_S)\n"
              "matrix rt_n = rt_d' * rt_d\n");
    pin(s, "first stage e(S) = the system's mpg block", "el(rt_n,1,1)", 0.0, 0.0);
    stage(s, "ivreg2 sfirst", "[price]length", "[price]turn", 70);
    roundTrip(s, "ivreg2 sfirst", "[price]length", "[price]turn", "regress price mpg", 70);
    // the weighted first stage (savefirst under fweight, stored from the native fit)
    runSrc(s, use + "gen w = 1 + mod(_n,3)\nestimates clear\n"
                     "quietly ivreg2 price weight (mpg = length turn) [fw=w], savefirst\n"
                     "quietly estimates restore _ivreg2_mpg\n");
    pin(s, "first [fw]", "e(N)", 149);
    stage(s, "ivreg2 first [fw]", "length", "turn", 145);
    roundTrip(s, "ivreg2 first [fw]", "length", "turn", "regress price mpg", 145);
    // the integration review's u2 do-file (two endogenous regressors): the Wald F of the
    // stored fw first stage and of the reduced form, read again after save / use, equal
    // the ones from their e(b) / e(V) before the save (1.31517731003, 5.95093224776)
    const std::string u2 = "quietly ivreg2 price weight (mpg trunk = length turn headroom) [fw=w], savefirst\n"
                           "quietly estimates restore _ivreg2_mpg\n";
    runSrc(s, "estimates clear\n" + u2 + "quietly estimates save \"" + ster + "\", replace\n"
              "quietly regress price mpg\nquietly estimates use \"" + ster + "\"\n"
              "quietly test length turn\nscalar u2_F = r(F)\nestimates clear\n"
              "quietly ivreg2 price weight (mpg trunk = length turn headroom), saverf\n"
              "quietly estimates restore _ivreg2_price\nquietly estimates save \"" + ster + "\", replace\n"
              "quietly regress price mpg\nquietly estimates use \"" + ster + "\"\n"
              "quietly test length turn\nscalar u2_R = r(F)\n");
    pin(s, "review u2 fw first stage after estimates use", "u2_F", 1.31517731003, 1e-9);
    pin(s, "review u2 reduced form after estimates use", "u2_R", 5.95093224776, 1e-9);
    // ivreghdfe's first stage under absorb() (stored from the partialled fit)
    runSrc(s, "estimates clear\nquietly ivreghdfe price weight (mpg = length turn), absorb(rep78) savefirst\n"
              "quietly estimates restore _ivreg2_mpg\n");
    roundTrip(s, "ivreghdfe absorb first", "length", "turn", "regress price mpg", num(s, "e(df_r)"));
    // a regress fit's whole e() comes back too (bank 6026847c: `estimates save m1`,
    // `regress price mpg`, `estimates use m1`, `ereturn list`)
    runSrc(s, use + "quietly regress price mpg weight foreign\nquietly estimates save \"" + ster +
                  "\", replace\nquietly regress price mpg\nquietly estimates use \"" + ster + "\"\n");
    w2check(str(s, "`e(title)'|`e(model)'|`e(vce)'|`e(cmdline)'|`e(estat_cmd)'|`e(predict)'|`e(marginsok)'|"
                   "`e(properties)'") ==
                "Linear regression|ols|ols|regress price mpg weight foreign|regress_estat|regres_p|XB default|b V",
            "estimates use 6026847c: regress's e() macros come back (got " +
                str(s, "`e(title)'|`e(model)'|`e(vce)'|`e(cmdline)'|`e(estat_cmd)'|`e(predict)'|"
                       "`e(marginsok)'|`e(properties)'") + ")");
    pin(s, "estimates use 6026847c", "e(ll)", -670.0990140763248, 1e-10);
    pin(s, "estimates use 6026847c", "e(ll_0)", -695.7128688987767, 1e-10);
    pin(s, "estimates use 6026847c", "e(sum_w)", 74.0, 0.0);
    pin(s, "estimates use 6026847c", "e(r2_a)", .4781119342139735, 1e-10);
    // ivreg2 puts a factor's base level back into each stage's e(b) and e(V) at zero
    // (AddOmitted over the instruments as given: excluded, then included); e(S) keeps the
    // columns the fit used (before: 0b.foreign was missing from every stage's e(b))
    runSrc(s, use + "estimates clear\n"
                    "quietly ivreg2 price weight i.foreign (mpg = length turn), savefirst saverf savesfirst\n"
                    "quietly estimates restore _ivreg2_mpg\n");
    w2check(str(s, "`: colnames e(b)'") == "length turn weight 0b.foreign 1.foreign _cons" &&
                str(s, "`: colnames e(S)'") == "length turn weight 1.foreign _cons",
            "ivreg2 stored first stage with i.foreign: e(b) length turn weight 0b.foreign 1.foreign _cons, "
            "e(S) without the base (got " + str(s, "`: colnames e(b)'") + " / " +
                str(s, "`: colnames e(S)'") + ")");
    pin(s, "first stage base column", "_b[0b.foreign]", 0.0, 0.0);
    pin(s, "first stage base column", "el(e(V),4,4)", 0.0, 0.0);
    pin(s, "first stage base column", "el(e(V),4,1)", 0.0, 0.0);
    stage(s, "ivreg2 first i.foreign", "length", "turn", 69);
    runSrc(s, "quietly estimates restore _ivreg2_price\n");
    w2check(str(s, "`: colnames e(b)'") == "length turn weight 0b.foreign 1.foreign _cons",
            "ivreg2 stored rf with i.foreign: e(b) carries 0b.foreign (got " + str(s, "`: colnames e(b)'") + ")");
    runSrc(s, "quietly estimates restore _ivreg2_sfirst_price\n");
    w2check(str(s, "`: colfullnames e(b)'") ==
                "price:length price:turn price:weight price:0b.foreign price:1.foreign price:_cons "
                "mpg:length mpg:turn mpg:weight mpg:0b.foreign mpg:1.foreign mpg:_cons" &&
                num(s, "colsof(e(S))") == 10.0,
            "ivreg2 stored sfirst with i.foreign: each equation carries 0b.foreign, e(S) 10 x 10 (got " +
                str(s, "`: colfullnames e(b)'") + ")");
    // a factor among the excluded instruments: its base goes back in place, unless
    // ivreghdfe's bvclean asks for the stage on the columns the fit used
    runSrc(s, "estimates clear\nquietly ivreghdfe price weight (mpg = length turn i.foreign), savefirst\n"
              "quietly estimates restore _ivreg2_mpg\nlocal bv0 : colnames e(b)\nestimates clear\n"
              "quietly ivreghdfe price weight (mpg = length turn i.foreign), savefirst bvclean\n"
              "quietly estimates restore _ivreg2_mpg\nlocal bv1 : colnames e(b)\n");
    w2check(s.eval.locals.get("bv0", "?") == "length turn 0b.foreign 1.foreign weight _cons" &&
                s.eval.locals.get("bv1", "?") == "length turn 1.foreign weight _cons",
            "ivreghdfe stored first stage: 0b.foreign put back among the excluded instruments, not under "
            "bvclean (got " + s.eval.locals.get("bv0", "?") + " / " + s.eval.locals.get("bv1", "?") + ")");
    // the stored first stage is the system's block under ivreg2's dof() (N - L - dofminus
    // - sdofminus) and without the partialled-out terms (the engine's own regression kept
    // weight and _cons under partial(weight) and ignored dofminus())
    runSrc(s, "estimates clear\nquietly ivreg2 price weight (mpg = length turn), savefirst dofminus(2)\n"
              "quietly estimates restore _ivreg2_mpg\n");
    pin(s, "first stage dofminus(2)", "e(df_r)", 68.0, 0.0);
    stage(s, "ivreg2 first dofminus(2)", "length", "turn", 68);
    runSrc(s, "estimates clear\nquietly ivreg2 price weight (mpg = length turn), savefirst partial(weight)\n"
              "quietly estimates restore _ivreg2_mpg\n");
    w2check(str(s, "`: colnames e(b)'") == "length turn",
            "ivreg2 stored first stage under partial(weight): e(b) length turn (got " +
                str(s, "`: colnames e(b)'") + ")");
  }

  {
    piet::SessionState f(workdir + "/fat");
    fs::create_directories(workdir + "/fat", ec);
    const std::string prep =
        "sysuse fatalities, clear\negen sid = group(state)\nxtset sid year\n"
        "gen double frate = fatal/pop*10000\n";
    // xtivreg2, fe: the stages are fits on the within-transformed data, so a refit on the
    // data in memory is another model (before: test F 14.46 on df 333 where the posted
    // e(b)/e(V) give 1.455 on df_r 285). The reduced form is xtreg, fe's regression.
    runSrc(f, prep + "quietly xtreg frate spirits drinkage unemp, fe\nscalar x_b = _b[spirits]\n"
                     "scalar x_s = _se[spirits]\nscalar x_r = e(rmse)\nestimates clear\n"
                     "quietly xtivreg2 frate unemp (beertax = spirits drinkage), fe savefirst saverf\n"
                     "quietly estimates restore _xtivreg2_frate\n");
    pin(f, "fe rf", "_b[spirits] / x_b", 1.0, 1e-10);
    pin(f, "fe rf", "_se[spirits] / x_s", 1.0, 1e-10);
    pin(f, "fe rf", "e(rmse) / x_r", 1.0, 1e-10);
    w2check(str(f, "`e(cmd)' `e(model)' `e(depvar)'") == "xtivreg2 rf frate" && num(f, "colsof(e(b))") == 3.0,
            "xtivreg2 fe stored rf: e(cmd) xtivreg2, e(model) rf, e(depvar) frate, e(b) 1 x 3 (not the IV fit's 1 x 2)");
    stage(f, "xtivreg2 fe rf", "spirits", "drinkage", 285);
    // xtivreg2, fe re-posts the reduced form and the first stages with its panel results
    // and the empty title of a restored result, inside `preserve` (no _est_ variable)
    auto fePanel = [&](const std::string& what) {
      w2check(str(f, "`e(xtmodel)'|`e(predict)'|`e(ivar)'|`e(tvar)'|`e(estimates_title)'") ==
                  "fe|xtivreg2_p|sid|year|",
              "xtivreg2 fe stored " + what + ": e(xtmodel)|e(predict)|e(ivar)|e(tvar)|e(estimates_title) (got " +
                  str(f, "`e(xtmodel)'|`e(predict)'|`e(ivar)'|`e(tvar)'|`e(estimates_title)'") + ")");
      pin(f, "fe " + what, "e(N_g)", 48.0, 0.0);
      pin(f, "fe " + what, "e(df_a)", 48.0, 0.0);
      pin(f, "fe " + what, "e(df_b)", 3.0, 0.0);
      pin(f, "fe " + what, "e(df_m)", 51.0, 0.0);
      pin(f, "fe " + what, "e(sigma_e) / e(rmse)", 1.0, 0.0);
      pin(f, "fe " + what, "e(g_min) + e(g_avg) + e(g_max)", 21.0, 0.0);
      pin(f, "fe " + what, "colsof(e(S))", 3.0, 0.0);
    };
    fePanel("rf");
    roundTrip(f, "xtivreg2 fe rf", "spirits", "drinkage", "regress frate unemp", 285);
    runSrc(f, "quietly estimates restore _xtivreg2_beertax\n");
    w2check(str(f, "`e(cmd)' `e(model)' `e(depvar)'") == "xtivreg2 first beertax" && num(f, "colsof(e(b))") == 3.0,
            "xtivreg2 fe stored first stage: e(cmd) xtivreg2, e(model) first, e(depvar) beertax, e(b) 1 x 3");
    stage(f, "xtivreg2 fe first", "spirits", "drinkage", 285);
    fePanel("first stage");
    runSrc(f, "capture confirm variable _est__xtivreg2_beertax\nlocal fev = _rc\n");
    w2check(f.eval.locals.get("fev", "?") == "111", "xtivreg2 fe stores its stages inside preserve: no _est_ variable");
    roundTrip(f, "xtivreg2 fe first", "spirits", "drinkage", "regress frate unemp", 285);
    // xtivreg2, fd: the stages are fits on the first-differenced data; the reduced form
    // is regress on the differences
    runSrc(f, prep + "quietly regress D.frate D.spirits D.drinkage D.unemp\nscalar d_b = _b[D.spirits]\n"
                     "scalar d_s = _se[D.spirits]\nscalar d_r = e(rmse)\nestimates clear\n"
                     "quietly xtivreg2 frate unemp (beertax = spirits drinkage), fd savefirst saverf\n"
                     "quietly estimates restore _xtivreg2_D_frate\n");
    pin(f, "fd rf", "_b[D.spirits] / d_b", 1.0, 1e-10);
    pin(f, "fd rf", "_se[D.spirits] / d_s", 1.0, 1e-10);
    pin(f, "fd rf", "e(rmse) / d_r", 1.0, 1e-10);
    stage(f, "xtivreg2 fd rf", "D.spirits", "D.drinkage", 284);
    // under fd the stages are ivreg2's own postings on the differenced data, stored
    // before xtivreg2's `preserve` (no re-post: e(cmd) ivreg2, ivreg2's title, no panel
    // results, the _est_ variable stays)
    w2check(str(f, "`e(cmd)'|`e(estimates_title)'|`e(xtmodel)'") == "ivreg2|Reduced-form regression: D.frate|" &&
                std::isnan(num(f, "e(N_g)")) && num(f, "colsof(e(S))") == 4.0,
            "xtivreg2 fd stored rf: e(cmd) ivreg2, ivreg2's title, no panel results, e(S) 4 x 4 (got " +
                str(f, "`e(cmd)'|`e(estimates_title)'|`e(xtmodel)'") + ")");
    roundTrip(f, "xtivreg2 fd rf", "D.spirits", "D.drinkage", "regress frate unemp", 284);
    runSrc(f, "quietly estimates restore _xtivreg2_D_beertax\n");
    w2check(str(f, "`e(model)' `e(depvar)'") == "first D.beertax" && num(f, "colsof(e(b))") == 4.0,
            "xtivreg2 fd stored first stage: e(model) first, e(depvar) D.beertax, e(b) 1 x 4");
    stage(f, "xtivreg2 fd first", "D.spirits", "D.drinkage", 284);
    w2check(str(f, "`e(cmd)'|`e(estimates_title)'") == "ivreg2|First-stage regression: D.beertax" &&
                num(f, "colsof(e(S))") == 4.0,
            "xtivreg2 fd stored first stage: e(cmd) ivreg2, ivreg2's title, e(S) 4 x 4 (got " +
                str(f, "`e(cmd)'|`e(estimates_title)'") + ")");
    runSrc(f, "capture confirm variable _est__xtivreg2_D_beertax\nlocal fdv = _rc\n");
    w2check(f.eval.locals.get("fdv", "?") == "0", "xtivreg2 fd: the stage's _est_ variable stays on the data");
    roundTrip(f, "xtivreg2 fd first", "D.spirits", "D.drinkage", "regress frate unemp", 284);
  }
  fs::remove_all(workdir, ec);
}
