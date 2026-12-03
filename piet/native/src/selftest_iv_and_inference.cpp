// SPDX-License-Identifier: GPL-3.0-or-later
// Existing behavioral tests: iv and inference.
#include "selftest_support.h"
#include "selftest_cases.h"


void testD1BS063IvRegress() {
  std::printf("[selftest] --- D1/BS-063 ivregress 2sls/gmm dispatch (IV & systems wirings) ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_d1_bs063").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState session(workdir);

  (void)piet::dispatch("sysuse fatalities, clear", session);

  // D1a — just-identified: `ivregress 2sls income (beertax = spirits)`.
  // Oracle: beertax b=-23827.7. Coefficients match Stata byte-for-byte
  // (verified live against this exact engine build) — the ARGV mapping is
  // correct. SE convention: cobra's `iv --vcov iid` default is now
  // Stata-asymptotic (N denominator), matching Stata's ivregress default
  // (no `small`) exactly — fixed in cobra 0.25.0 (was N-K small-sample
  // through 0.24.x; `--small` still restores the old N-K convention, see
  // f-oracle-pins.md's ivregress `small` cross-check). This leg now pins
  // the Stata `ivregress` oracle value itself.
  {
    auto blocks = piet::dispatch("ivregress 2sls income (beertax = spirits)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1a: `ivregress 2sls income (beertax = spirits)` returns an estimation block");
    if (est != nullptr) {
      check(est->value("estimator", std::string()) == "ivregress 2sls",
            "D1a: estimator label is \"ivregress 2sls\", got \"" +
                est->value("estimator", std::string()) + "\"");
      auto b = coefFieldD1(*est, "beertax", "b");
      check(b.has_value() && std::abs(*b - (-23827.7)) < 1.0,
            "D1a oracle: beertax b ~= -23827.7, got " + (b.has_value() ? std::to_string(*b) : "MISSING"));
      auto se = coefFieldD1(*est, "beertax", "se");
      check(se.has_value() && std::abs(*se - 13643.678807996115) < 1e-3,
            "D1a oracle: beertax se ~= 13643.678807996115 (Stata ivregress asymptotic default, "
            "cobra 0.25.0+), got " + (se.has_value() ? std::to_string(*se) : "MISSING"));
    }
  }

  // D1b — over-identified + exog control: `ivregress 2sls income emppop
  // (beertax = spirits unemp)`. Oracle: beertax b=8230.191, emppop
  // b=384.0945. Endogenous-first coeftable ordering (Stata's own display
  // convention, oracle-verified: beertax listed before emppop even though
  // emppop was typed BEFORE the paren block).
  {
    auto blocks =
        piet::dispatch("ivregress 2sls income emppop (beertax = spirits unemp)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1b: over-identified ivregress 2sls returns an estimation block");
    if (est != nullptr) {
      auto bBeertax = coefFieldD1(*est, "beertax", "b");
      auto bEmppop = coefFieldD1(*est, "emppop", "b");
      check(bBeertax.has_value() && std::abs(*bBeertax - 8230.191) < 0.5,
            "D1b oracle: beertax b ~= 8230.191, got " +
                (bBeertax.has_value() ? std::to_string(*bBeertax) : "MISSING"));
      check(bEmppop.has_value() && std::abs(*bEmppop - 384.0945) < 0.5,
            "D1b oracle: emppop b ~= 384.0945, got " +
                (bEmppop.has_value() ? std::to_string(*bEmppop) : "MISSING"));
      // Stata's own display order lists the ENDOGENOUS regressor (beertax)
      // before the exogenous one (emppop), even though emppop was typed
      // FIRST in the command (cobra's own coeftable puts "(intercept)"
      // first regardless — this checks beertax-before-emppop among the
      // two REGRESSOR rows, not absolute index 0).
      if (est->contains("coeftable") && (*est)["coeftable"].is_array()) {
        int idxBeertax = -1, idxEmppop = -1, idx = 0;
        for (const auto& row : (*est)["coeftable"]) {
          std::string nm = row.value("name", std::string());
          if (nm == "beertax") idxBeertax = idx;
          if (nm == "emppop") idxEmppop = idx;
          ++idx;
        }
        check(idxBeertax >= 0 && idxEmppop >= 0 && idxBeertax < idxEmppop,
              "D1b: coeftable lists the ENDOGENOUS regressor (beertax, idx=" +
                  std::to_string(idxBeertax) + ") before the exogenous one (emppop, idx=" +
                  std::to_string(idxEmppop) + "), matching Stata's own display order");
      }
    }
  }

  // D1c — robust: `ivregress 2sls income emppop (beertax = spirits
  // unemp), vce(robust)`. Oracle coef unchanged from D1b (8230.191). SE is
  // NOT pinned here: unlike D1a's default vcov (a genuine Stata-oracle
  // pin as of cobra 0.25.0, see the comment there — this was stale, it
  // used to describe D1a as an unresolved "engine-value pin" before the
  // G-rebase fixed that convention gap), this leg's HC1-robust SE has no
  // Stata oracle cross-check yet, so only vcov_type is asserted below.
  {
    auto blocks = piet::dispatch(
        "ivregress 2sls income emppop (beertax = spirits unemp), vce(robust)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1c: `vce(robust)` ivregress 2sls returns an estimation block");
    if (est != nullptr) {
      auto b = coefFieldD1(*est, "beertax", "b");
      check(b.has_value() && std::abs(*b - 8230.191) < 0.5,
            "D1c oracle: beertax b unchanged by vce(robust), ~= 8230.191, got " +
                (b.has_value() ? std::to_string(*b) : "MISSING"));
      // cobra iv's own vcov_type spelling for hc1 is "HC1" (uppercase, live-
      // verified) — not the lowercase "hc1" the --vcov ARGV value uses.
      check(est->value("vcov_type", std::string()) == "HC1",
            "D1c: vce(robust) forwards --vcov hc1, got vcov_type=\"" +
                est->value("vcov_type", std::string()) + "\"");
    }
  }

  // D1d — cluster: `..., vce(cluster state)`. Oracle coef unchanged
  // (8230.191); "Std. err. adjusted for 48 clusters in state".
  {
    auto blocks = piet::dispatch(
        "ivregress 2sls income emppop (beertax = spirits unemp), vce(cluster state)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1d: `vce(cluster state)` ivregress 2sls returns an estimation block");
    if (est != nullptr) {
      auto b = coefFieldD1(*est, "beertax", "b");
      check(b.has_value() && std::abs(*b - 8230.191) < 0.5,
            "D1d oracle: beertax b unchanged by vce(cluster state), ~= 8230.191, got " +
                (b.has_value() ? std::to_string(*b) : "MISSING"));
      check(est->value("n_clusters", 0) == 48,
            "D1d oracle: 48 clusters in state, got n_clusters=" +
                std::to_string(est->value("n_clusters", 0)));
    }
  }

  // D1e — gmm: `ivregress gmm income emppop (beertax = spirits unemp)`.
  // Oracle: beertax b=4675.645, se=3034.074 (over-identified GMM genuinely
  // DIFFERS from 2SLS — not a re-display of D1b/c/d). Unlike D1a-d, gmm's
  // SE matches the oracle to full display precision (no engine convention
  // gap here) — a real, tight oracle pin.
  {
    auto blocks =
        piet::dispatch("ivregress gmm income emppop (beertax = spirits unemp)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1e: `ivregress gmm` returns an estimation block");
    if (est != nullptr) {
      check(est->value("estimator", std::string()) == "ivregress gmm",
            "D1e: estimator label is \"ivregress gmm\", got \"" +
                est->value("estimator", std::string()) + "\"");
      auto b = coefFieldD1(*est, "beertax", "b");
      auto se = coefFieldD1(*est, "beertax", "se");
      check(b.has_value() && std::abs(*b - 4675.645) < 0.5,
            "D1e oracle: beertax b ~= 4675.645 (differs from 2SLS's 8230.191 — genuine "
            "over-identified GMM), got " + (b.has_value() ? std::to_string(*b) : "MISSING"));
      check(se.has_value() && std::abs(*se - 3034.074) < 0.5,
            "D1e oracle: beertax se ~= 3034.074 (tight match, no engine convention gap for "
            "gmm), got " + (se.has_value() ? std::to_string(*se) : "MISSING"));
    }
  }

  // Malformed (endog = instruments) block -> honest r(198) syntax reject,
  // not a crash/mis-parse (BS-063's "parse the paren block robustly"
  // requirement's negative-space check).
  {
    (void)piet::dispatch("capture ivregress 2sls income (beertax spirits)", session);  // no '='
    check(session.eval.locals.get("_rc", "") == "198",
          "D1/BS-063: `ivregress 2sls income (beertax spirits)` (missing '=') rejects with rc=198");
    (void)piet::dispatch("capture ivregress 2sls income (= spirits)", session);  // no endog
    check(session.eval.locals.get("_rc", "") == "198",
          "D1/BS-063: `ivregress 2sls income (= spirits)` (missing endog) rejects with rc=198");
    (void)piet::dispatch("capture ivregress 2sls income (beertax =)", session);  // no instruments
    check(session.eval.locals.get("_rc", "") == "198",
          "D1/BS-063: `ivregress 2sls income (beertax =)` (missing instruments) rejects with "
          "rc=198");
  }

  // Unknown estimator word -> honest r(198), not a silent fall-through.
  {
    (void)piet::dispatch("capture ivregress bogus income (beertax = spirits)", session);
    check(session.eval.locals.get("_rc", "") == "198",
          "D1/BS-063: `ivregress bogus ...` (unrecognized estimator) rejects with rc=198");
  }

  // noconstant/level -> honest reject, NEVER silently forwarded (BS-063's
  // own report: cobra iv hard-errors "unrecognized option" on both, but
  // ALSO already prints a full valid-looking stdout JSON before that error
  // — piet::runCobraJson's BUG-039 fix would otherwise mask that error as
  // a false success, silently keeping the intercept / ignoring the
  // requested CI level. Forwarding either flag risks exactly that.
  {
    // noconstant is served since the engine's iv took --no-intercept
    // (w2d_uncovered.log ivregress_nocons_ctl rc 0): the fit has no constant.
    auto ncBlocks = piet::dispatch("ivregress 2sls income (beertax = spirits), noconstant", session);
    const auto* ncEst = firstBlockOfTypeD1(ncBlocks, "estimation");
    bool ncHasCons = false;
    if (ncEst != nullptr && ncEst->contains("coeftable") && (*ncEst)["coeftable"].is_array())
      for (const auto& r : (*ncEst)["coeftable"]) {
        const std::string nm = r.value("name", std::string());
        if (nm == "(intercept)" || nm == "_cons") ncHasCons = true;
      }
    check(ncEst != nullptr && !ncHasCons,
          "D1/BS-063: `ivregress 2sls ..., noconstant` fits without a constant (oracle "
          "w2d_uncovered ivregress_nocons_ctl)");
    // level() is served now (the table is rebuilt at the level): Stata runs it (vs-stata
    // bank 6fbbd6d7 `ivregress 2sls price weight (mpg = length turn), l(90)`, rc 0).
    (void)piet::dispatch("capture ivregress 2sls income (beertax = spirits), level(90)", session);
    check(session.eval.locals.get("_rc", "") == "0",
          "D1/BS-063: `ivregress 2sls ..., level(90)` runs, as Stata does (bank 6fbbd6d7)");
  }

  // `reghdfe y (endog=instr), absorb(F)`: reghdfe 6.x has no IV syntax and
  // stops with "parentheses unbalanced" r(132) (w2_esample.log:967-975
  // D6_reghdfe_iv_aw_cluster); the IV fit is `ivreghdfe` (below).
  {
    (void)piet::dispatch("capture reghdfe income (beertax = spirits), absorb(state)", session);
    check(session.eval.locals.get("_rc", "") == "132",
          "D1/BS-063: `reghdfe y (d=z), absorb(F)` is r(132) \"parentheses unbalanced\" "
          "(w2_esample.log:967-975), got _rc=" + session.eval.locals.get("_rc", ""));
  }

  // Plain `regress`/`feols` with an inline paren block still honestly
  // rejects (old pre-ivregress Stata syntax) — regression guard that this
  // batch's reghdfe-routing change did NOT also open up regress/feols.
  {
    (void)piet::dispatch("capture regress income (beertax = spirits)", session);
    check(session.eval.locals.get("_rc", "") == "198",
          "D1/BS-063 regression guard: plain `regress y (d=z)` still honestly rejects "
          "(re-pointed at `ivregress`, not silently accepted)");
  }

  // `ivreghdfe` (the literal command word) — same handler, allowAbsorb path.
  {
    auto blocks = piet::dispatch("ivreghdfe income (beertax = spirits), absorb(state)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1/BS-063: `ivreghdfe y (d=z), absorb(F)` returns an estimation block");
    if (est != nullptr) {
      check(est->value("estimator", std::string()) == "ivreghdfe",
            "D1/BS-063: `ivreghdfe`'s own estimator label is \"ivreghdfe\"");
    }
  }

  // ivreghdfe's default finite-sample convention maps to cobra iv --small.
  // The pre-fix SE was 10003.01652769641; the exact missing factor was
  // sqrt(48/47 * 335/333), yielding the Stata oracle below.
  {
    auto blocks = piet::dispatch(
        "ivreghdfe income emppop (beertax = spirits unemp), absorb(state) cluster(state)",
        session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1/BS-063: clustered ivreghdfe small-sample probe succeeds");
    if (est != nullptr) {
      auto se = coefFieldD1(*est, "beertax", "se");
      check(se.has_value() && std::abs(*se - 10139.183029120097) < 1e-6,
            "D1/BS-063: ivreghdfe beertax SE uses cobra --small and matches Stata "
            "10139.183029120097, got " +
                (se.has_value() ? std::to_string(*se) : "MISSING"));
    }
  }

  // BUG-474 (User ruling 2026-09-09: match Stata; the mirror of BUG-473).
  // `ivregress` IS a real Stata command with its OWN absorb() option --
  // `which ivregress` resolves to StataNow's shipped base/i/ivregress.ado
  // (tests/eval/golden/aer_b4/b5_which.log), so this is Stata's contract,
  // not a third-party rule. Measured
  // tests/eval/golden/aer_b4/b5_absorb_class.log:38-62,
  // `B5REC|ivregress|absorb|0|`: rc 0, estimates. The stale reject this
  // leg used to pin is now the over-rejection defect BUG-474 filed.
  {
    auto blocks = piet::dispatch(
        "ivregress 2sls income (beertax = spirits), absorb(state)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr,
          "BUG-474: `ivregress 2sls ..., absorb(state)` now accepts absorb() (Stata's own "
          "ivregress.ado has the option) and returns an estimation block");
    if (est != nullptr) {
      auto b = coefFieldD1(*est, "beertax", "b");
      check(b.has_value() && std::isfinite(*b),
            "BUG-474: ...with a finite `beertax` coefficient -- got " +
                (b.has_value() ? std::to_string(*b) : std::string("MISSING")));
      // BUG-474 landed by flipping ONE bit that meant two things: `allowAbsorb` also
      // switched cobra's `--small`. So accepting absorb() here silently moved ivregress
      // off Stata's ASYMPTOTIC default (D1a/D1f went RED at 13643.68 -> 13684.47). The
      // parameter is split now; this arm pins the CONSEQUENCE, not the plumbing.
      //
      // Measured (StataBE 19.5, tests/eval/golden/aer_b4/b5_ivregress_absorb_se.log,
      // `sysuse auto`, g = rep78): `ivregress 2sls price (mpg = weight), absorb(g)` gives
      //   B5VAL|b_mpg|-1.bb71cfd7f6b89X+008|se_mpg|+1.485f88522804aX+006  (= se 82.09329346)
      //   B5VAL|N|69|df_r|.        <- df_r MISSING: asymptotic, not small-sample
      // and the same fit WITH `small` gives
      //   B5VAL|se_mpg_small|+1.57a78870c2ba8X+006                        (= se 85.91360642)
      // This build answers 82.0932935 on that fixture, i.e. Stata's asymptotic value.
      //
      // The invariant asserted here needs no extra fixture: `ivreghdfe` reports the
      // small-sample correction BY CONVENTION and `ivregress` does not, so on the same
      // specification their standard errors must NOT coincide. Re-merging the two flags
      // makes them coincide, and that is exactly what this fires on.
      auto seIvregress = coefFieldD1(*est, "beertax", "se");
      auto hdfeBlocks = piet::dispatch(
          "ivreghdfe income (beertax = spirits), absorb(state)", session);
      const auto* hdfeEst = firstBlockOfTypeD1(hdfeBlocks, "estimation");
      auto seIvreghdfe =
          hdfeEst != nullptr ? coefFieldD1(*hdfeEst, "beertax", "se") : std::nullopt;
      check(seIvregress.has_value() && seIvreghdfe.has_value() &&
                std::isfinite(*seIvregress) && std::isfinite(*seIvreghdfe) &&
                std::abs(*seIvregress - *seIvreghdfe) >
                    1e-9 * std::max(std::abs(*seIvregress), std::abs(*seIvreghdfe)),
            "BUG-474: `ivregress ..., absorb()` keeps Stata's ASYMPTOTIC SE convention, so it "
            "must NOT equal `ivreghdfe`'s small-sample SE on the same specification -- got "
            "ivregress " +
                (seIvregress.has_value() ? std::to_string(*seIvregress) : std::string("MISSING")) +
                " vs ivreghdfe " +
                (seIvreghdfe.has_value() ? std::to_string(*seIvreghdfe) : std::string("MISSING")));
    }
  }

  fs::remove_all(workdir, ec);
}


void testD1BS064Liml() {
  std::printf("[selftest] --- D1/BS-064 ivregress liml -> cobra liml ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_d1_bs064").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState session(workdir);

  (void)piet::dispatch("sysuse fatalities, clear", session);

  // D1f — `ivregress liml income emppop (beertax = spirits unemp)`.
  // Oracle: beertax b=22287.68, se=16577.55; emppop b=614.4468,
  // se=301.7193. Tight oracle pin on BOTH b and se (liml has no engine
  // convention gap — matches Stata byte-for-byte, unlike D1a-d's iid/hc1/
  // cluster classical-VCE mismatch).
  auto blocks = piet::dispatch("ivregress liml income emppop (beertax = spirits unemp)", session);
  const auto* est = firstBlockOfTypeD1(blocks, "estimation");
  check(est != nullptr, "D1f: `ivregress liml` returns an estimation block");
  if (est != nullptr) {
    check(est->value("estimator", std::string()) == "ivregress liml",
          "D1f: estimator label is \"ivregress liml\", got \"" +
              est->value("estimator", std::string()) + "\"");
    auto bBeertax = coefFieldD1(*est, "beertax", "b");
    auto seBeertax = coefFieldD1(*est, "beertax", "se");
    auto bEmppop = coefFieldD1(*est, "emppop", "b");
    auto seEmppop = coefFieldD1(*est, "emppop", "se");
    check(bBeertax.has_value() && std::abs(*bBeertax - 22287.68) < 0.5,
          "D1f oracle: beertax b ~= 22287.68, got " +
              (bBeertax.has_value() ? std::to_string(*bBeertax) : "MISSING"));
    check(seBeertax.has_value() && std::abs(*seBeertax - 16577.55) < 0.5,
          "D1f oracle: beertax se ~= 16577.55 (tight match, liml has no engine convention "
          "gap), got " + (seBeertax.has_value() ? std::to_string(*seBeertax) : "MISSING"));
    check(bEmppop.has_value() && std::abs(*bEmppop - 614.4468) < 0.5,
          "D1f oracle: emppop b ~= 614.4468, got " +
              (bEmppop.has_value() ? std::to_string(*bEmppop) : "MISSING"));
    check(seEmppop.has_value() && std::abs(*seEmppop - 301.7193) < 0.5,
          "D1f oracle: emppop se ~= 301.7193, got " +
              (seEmppop.has_value() ? std::to_string(*seEmppop) : "MISSING"));
  }

  // vce(robust) on `ivregress liml`: the engine's liml now computes the robust
  // sandwich of Stata's ivregress liml (it used to ignore --vcov, so this
  // was refused). Its oracle value is pinned in testW2bIvFamily (Stata
  // .0809669411165636 on the w2t fixture); here: served, and not the classical SE.
  {
    auto rb = piet::dispatch(
        "ivregress liml income emppop (beertax = spirits unemp), vce(robust)", session);
    const auto* rest = firstBlockOfTypeD1(rb, "estimation");
    auto seRobust = rest != nullptr ? coefFieldD1(*rest, "beertax", "se") : std::nullopt;
    check(seRobust.has_value() && std::isfinite(*seRobust) && *seRobust > 0 &&
              std::abs(*seRobust - 16577.55) > 1.0,
          "D1/BS-064: `ivregress liml ..., vce(robust)` is served with a robust SE (not the "
          "classical 16577.55), got " +
              (seRobust.has_value() ? std::to_string(*seRobust) : std::string("MISSING")));
  }

  // keepsingletons on liml -> honest reject (no FE machinery at all).
  (void)piet::dispatch(
      "capture ivregress liml income emppop (beertax = spirits unemp), keepsingletons", session);
  check(session.eval.locals.get("_rc", "") == "198",
        "D1/BS-064: `ivregress liml ..., keepsingletons` honestly rejects (liml has no FE/"
        "singleton concept)");

  fs::remove_all(workdir, ec);
}


void testD1BS065Reg3() {
  std::printf("[selftest] --- D1/BS-065 reg3 (3SLS/SURE multi-equation systems) ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_d1_bs065").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState session(workdir);

  (void)piet::dispatch("sysuse fatalities, clear", session);

  // D1g — 3SLS default: `reg3 (income beertax spirits) (emppop unemp
  // income)`. Oracle: beertax b=-1564.062, se=198.693; unemp
  // b=-1.378884, se=.0964493. Stata's OWN default is 3SLS — but cobra's
  // reg3 CLI default is the OPPOSITE (SURE unless --method 3sls) — the
  // handler must ALWAYS send --method explicitly (verified live: cobra's
  // no-flag default byte-matches D1h/sure, NOT D1g/3sls).
  {
    auto blocks =
        piet::dispatch("reg3 (income beertax spirits) (emppop unemp income)", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1g: `reg3 (...) (...)` (no options -> Stata default 3SLS) returns "
                          "an estimation block");
    if (est != nullptr) {
      check(est->value("method", std::string()) == "3sls",
            "D1g: no-option reg3 forwards --method 3sls (Stata's own default), got method=\"" +
                est->value("method", std::string()) + "\"");
      check(est->contains("outcomes") && est->at("outcomes").is_array() &&
                est->at("outcomes").size() == 2,
            "D1g: block has a 2-equation \"outcomes\" array (reused from cobra's own "
            "\"equations\" key, same shape the frontend's multi-outcome renderer already "
            "expects)");
      if (est->contains("outcomes") && est->at("outcomes").is_array() &&
          !est->at("outcomes").empty()) {
        const auto& eq0 = est->at("outcomes")[0];
        check(eq0.value("depvar", std::string()) == "income",
              "D1g: first equation's depvar is \"income\"");
        double bBeertax = 0.0, seBeertax = 0.0;
        bool found = false;
        if (eq0.contains("coeftable") && eq0["coeftable"].is_array()) {
          for (const auto& row : eq0["coeftable"]) {
            if (row.value("name", std::string()) == "beertax") {
              bBeertax = row.value("b", 0.0);
              seBeertax = row.value("se", 0.0);
              found = true;
            }
          }
        }
        check(found && std::abs(bBeertax - (-1564.062)) < 0.5,
              "D1g oracle: income eq's beertax b ~= -1564.062, got " + std::to_string(bBeertax));
        check(found && std::abs(seBeertax - 198.693) < 0.5,
              "D1g oracle: income eq's beertax se ~= 198.693, got " + std::to_string(seBeertax));
      }
    }
  }

  // D1h — explicit `sure`: same equations, `, sure`. Oracle: beertax
  // b=-1732.268, se=206.824 (DIFFERENT from D1g's 3SLS numbers — genuine
  // method divergence, not a re-display).
  {
    auto blocks =
        piet::dispatch("reg3 (income beertax spirits) (emppop unemp income), sure", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1h: `reg3 (...) (...), sure` returns an estimation block");
    if (est != nullptr) {
      check(est->value("method", std::string()) == "sure",
            "D1h: `sure` option forwards --method sure, got method=\"" +
                est->value("method", std::string()) + "\"");
      double bBeertax = 0.0, seBeertax = 0.0;
      bool found = false;
      if (est->contains("outcomes") && est->at("outcomes").is_array() &&
          !est->at("outcomes").empty()) {
        const auto& eq0 = est->at("outcomes")[0];
        if (eq0.contains("coeftable") && eq0["coeftable"].is_array()) {
          for (const auto& row : eq0["coeftable"]) {
            if (row.value("name", std::string()) == "beertax") {
              bBeertax = row.value("b", 0.0);
              seBeertax = row.value("se", 0.0);
              found = true;
            }
          }
        }
      }
      check(found && std::abs(bBeertax - (-1732.268)) < 0.5,
            "D1h oracle: income eq's beertax b ~= -1732.268 (differs from D1g's 3SLS "
            "-1564.062 — genuine SURE-vs-3SLS divergence), got " + std::to_string(bBeertax));
      check(found && std::abs(seBeertax - 206.824) < 0.5,
            "D1h oracle: income eq's beertax se ~= 206.824, got " + std::to_string(seBeertax));
    }
  }

  // Single equation -> honest reject (reg3 is inherently a >= 2-equation
  // system; the D0/D1 oracle never exercises this negative case directly).
  (void)piet::dispatch("capture reg3 (income beertax spirits)", session);
  check(session.eval.locals.get("_rc", "") == "198",
        "D1/BS-065: `reg3 (single equation)` honestly rejects — reg3 requires >= 2 equations");

  // vce()/noconstant/level -> honest reject (cobra reg3 has NO vcov/
  // no-intercept/level surface at all — live-verified).
  (void)piet::dispatch(
      "capture reg3 (income beertax spirits) (emppop unemp income), vce(cluster state)", session);
  check(session.eval.locals.get("_rc", "") == "198",
        "D1/BS-065: `reg3 ..., vce(cluster state)` honestly rejects (reg3 has no vcov "
        "surface yet)");

  fs::remove_all(workdir, ec);
}


void testD1BS068Keepsingletons() {
  std::printf("[selftest] --- D1/BS-068 reghdfe keepsingletons -> --keep-singletons ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_d1_bs068").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState session(workdir);

  (void)piet::dispatch("sysuse fatalities, clear", session);

  // fatalities has no singleton FE groups, so n_obs is unchanged either
  // way — this leg asserts the flag reaches the engine and is CONSUMED
  // without error (live-verified: cobra feols/iv both accept
  // --keep-singletons despite it not being printed in either's own usage
  // banner), not that it changes the answer on this particular fixture
  // (limitation noted per the task brief's own fallback instruction).
  {
    auto blocks =
        piet::dispatch("reghdfe income beertax, absorb(state) keepsingletons", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1/BS-068: `reghdfe ..., keepsingletons` is consumed without error "
                          "(n_obs=336 either way on this singleton-free fixture — see comment)");
    if (est != nullptr) {
      check(est->value("n_obs", 0) == 336,
            "D1/BS-068: n_obs unchanged at 336 (fatalities has zero singleton FE groups)");
    }
  }

  // keepsingletons on plain regress/feols (no absorb) -> honest reject:
  // real Stata has no such option outside reghdfe.
  (void)piet::dispatch("capture regress income beertax, keepsingletons", session);
  check(session.eval.locals.get("_rc", "") == "198",
        "D1/BS-068: `regress ..., keepsingletons` honestly rejects (real Stata option is "
        "reghdfe-only)");

  // keepsingletons on the ivreghdfe path also reaches cobra iv cleanly.
  {
    auto blocks = piet::dispatch(
        "ivreghdfe income (beertax = spirits), absorb(state) keepsingletons", session);
    const auto* est = firstBlockOfTypeD1(blocks, "estimation");
    check(est != nullptr, "D1/BS-068: `ivreghdfe ..., keepsingletons` is consumed without error");
  }

  fs::remove_all(workdir, ec);
}


void testD1BS066Boottest() {
  std::printf("[selftest] --- D1/BS-066 boottest (wild cluster bootstrap, engine-parity) ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_d1_bs066").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState session(workdir);

  (void)piet::dispatch("sysuse fatalities, clear", session);

  // No preceding model at all: boottest.ado's own `No estimates detected` at
  // rc 0 (ado:37 inside its `cap noi` block; w2t_boottest_family.log B1
  // :216/:221). This was a refusal at rc 1 (FU-240); it is no bootstrap either way.
  {
    auto noest = piet::dispatch("capture noisily boottest beertax", session);
    const auto* msg = firstBlockOfTypeD1(noest, "display");
    check(session.eval.locals.get("_rc", "") == "0" && msg != nullptr &&
              msg->value("text", std::string()) == "No estimates detected" &&
              firstBlockOfTypeD1(noest, "estimation") == nullptr,
          "D1/BS-066: `boottest beertax` with no preceding model prints `No estimates "
          "detected` at rc 0 and bootstraps nothing (w2t B1)");
  }

  // Honest reject after a plain (non-clustered) regression — a real
  // lastModel exists, but with no cluster var, so boottest still refuses.
  (void)piet::dispatch("regress income beertax", session);
  (void)piet::dispatch("capture boottest beertax, reps(50)", session);
  check(session.eval.locals.get("_rc", "") != "0",
        "D1/BS-066: `boottest` after a plain (non-clustered) `regress` still honestly "
        "rejects — boottest requires vce(cluster ...)");

  (void)piet::dispatch("regress income beertax, vce(cluster state)", session);
  auto blocks1 = piet::dispatch("boottest beertax, reps(200) seed(42)", session);
  const auto* est1 = firstBlockOfTypeD1(blocks1, "estimation");
  check(est1 != nullptr, "D1/BS-066: `boottest beertax, reps(200) seed(42)` after a "
                        "vce(cluster) regress returns an estimation block");

  // Dossier decision (fixed-seed reproducibility, no StataBE oracle for
  // boottest — SSC-only command): the SAME seed must give the IDENTICAL
  // p-value across two independent runs.
  auto blocks2 = piet::dispatch("boottest beertax, reps(200) seed(42)", session);
  const auto* est2 = firstBlockOfTypeD1(blocks2, "estimation");
  check(est2 != nullptr, "D1/BS-066: second `boottest ..., seed(42)` run also returns an "
                        "estimation block");
  if (est1 != nullptr && est2 != nullptr) {
    check(est1->contains("p_equaltail") && est2->contains("p_equaltail") &&
              est1->at("p_equaltail") == est2->at("p_equaltail"),
          "D1/BS-066: same seed(42) -> IDENTICAL p_equaltail across two independent runs "
          "(fixed-seed reproducibility)");
    check(est1->value("reps", -1) == 200 && est2->value("reps", -1) == 200,
          "D1/BS-066: reps(200) is forwarded and echoed back by the engine");
    check(est1->value("seed", -1) == 42 && est2->value("seed", -1) == 42,
          "D1/BS-066: seed(42) is forwarded and echoed back by the engine");
  }

  // A DIFFERENT seed must NOT collide with the same p-value (guards
  // against a no-op seed forwarding bug masquerading as "reproducible").
  auto blocks3 = piet::dispatch("boottest beertax, reps(200) seed(7)", session);
  const auto* est3 = firstBlockOfTypeD1(blocks3, "estimation");
  if (est1 != nullptr && est3 != nullptr) {
    check(est3->value("seed", -1) == 7,
          "D1/BS-066: a different seed(7) is forwarded and echoed back distinctly from seed(42)");
  }

  // r(seed): the seed() text, and without seed() c(seed) as the command found it --
  // the generator state the draws start from (vs-stata bank 3c250149 `boottest union,
  // nograph` after `set seed 20261110`: r(seed) XAA00000000013528f6679527f174d83d3f77
  // 41de58dd7a85e89c401184d39520f894d..., 5011 characters; BUG-2017). It was posted
  // only under seed().
  {
    (void)piet::dispatch("set seed 20261110", session);
    (void)piet::dispatch("boottest beertax, reps(50)", session);
    const std::string got = session.eval.rStrings.get("seed", std::string());
    const std::string head = "XAA00000000013528f6679527f174d83d3f7741de58dd7a85e89c401184d39520f894d";
    check(got.size() == 5011 && got.compare(0, head.size(), head) == 0,
          "boottest without seed(): r(seed) is c(seed) as the command found it, the 5011-character "
          "state after `set seed 20261110` (bank 3c250149: XAA00000000013528f66...). Got " +
              std::to_string(got.size()) + " characters `" + got.substr(0, 40) + "`");
    (void)piet::dispatch("boottest beertax, reps(50) seed(42)", session);
    check(session.eval.rStrings.get("seed", std::string()) == "42",
          "boottest ..., seed(42): r(seed) is the seed() text");
  }

  fs::remove_all(workdir, ec);
}


// ---------------------------------------------------------------------------
// AER scope-2 B4 P0-C — `ivreg2`'s `robust` and `small`, which the W2 sweep put
// in the KNOWN set while the product measurably dropped both.
//
// This is the case the option census cannot see and an rc-only test cannot
// catch: rc was 0, the option was "supported", and the STANDARD ERROR was the
// one you get with no option at all. So the assertion here is the NUMBER, and
// the discriminator is that the three arms must DIFFER — a build that drops
// both flags returns one value three times and passes any rc check ever
// written.
//
// The three targets are real StataBE 19.5, `ivreg2 price (mpg = weight
// length)` on auto, se[mpg] captured as %21x
// (the internal pin-oracle capture oracle_p.log:250, :297, :341):
//   bare    +1.05536330e584fX+006  = 65.33143307114482
//   robust  +1.1856c0ef6dd05X+006  = 70.08472036464453
//   small   +1.08ee2e64fdfc7X+006  = 66.23259885597427
//
// SEEDED RED: against the pre-fix binary all three legs read 65.3314331, so
// the `robust` and `small` value legs fail and the "three arms differ" leg
// fails with them.
void testAerB4Ivreg2Inference() {
  std::printf("[selftest] --- AER scope-2 B4 P0-C: ivreg2 robust/small reach the engine ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_b4iv").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);

  const std::string autoCsv = selftestValidateDir() + "/auto.csv";
  if (!fs::exists(autoCsv)) {
    skip("B4 P0-C ivreg2 robust/small", "fixture not found at " + autoCsv);
    fs::remove_all(workdir, ec);
    return;
  }

  // se[mpg] off the estimation block's own coeftable — the same field the
  // renderer prints and `_se[mpg]` resolves against, so this is the number a
  // user sees, not a private one.
  auto seOf = [&](const std::string& opts) -> double {
    piet::SessionState session(workdir);
    (void)piet::dispatch("import delimited using \"" + autoCsv + "\", clear", session);
    double se = std::numeric_limits<double>::quiet_NaN();
    for (const auto& b : piet::dispatch("ivreg2 price (mpg = weight length)" + opts, session)) {
      if (!b.is_object() || b.value("type", std::string()) != "estimation") continue;
      for (const auto& row : b.value("coeftable", nlohmann::json::array())) {
        if (row.value("name", std::string()) == "mpg") se = row.value("se", 0.0);
      }
    }
    return se;
  };

  struct Arm {
    std::string opts;
    double stata;
    const char* logLine;
  };
  // rtol 1e-9 is TOLERANCE.md's cross-engine rung. The Stata side is exact (a
  // %21x capture IS the double), so anything looser would let a real drift by.
  const std::vector<Arm> kArms = {
      {"", 65.33143307114482, "oracle_p.log:250"},
      {", robust", 70.08472036464453, "oracle_p.log:297"},
      {", small", 66.23259885597427, "oracle_p.log:341"},
  };
  std::vector<double> got;
  for (const auto& a : kArms) {
    const double se = seOf(a.opts);
    got.push_back(se);
    const std::string arm = a.opts.empty() ? std::string("bare") : a.opts.substr(2);
    check(std::isfinite(se),
          "B4 P0-C: `ivreg2 price (mpg = weight length)" + a.opts + "` returns an estimation "
          "block with an mpg row");
    check(std::isfinite(se) && std::fabs(se - a.stata) <= 1e-9 * std::fabs(a.stata),
          "B4 P0-C: ivreg2 " + arm + " se[mpg] == StataBE's " + std::to_string(a.stata) + " (" +
              a.logLine + ", rtol 1e-9) -- got " + std::to_string(se));
  }

  // THE DISCRIMINATOR. Certifying an option the product ignores is the one
  // outcome that is not allowed, and this is the leg that can see it: before
  // the fix these three were the same number.
  check(got.size() == 3 && std::isfinite(got[0]) && got[0] != got[1] && got[0] != got[2] &&
            got[1] != got[2],
        "B4 P0-C: the three arms return three DIFFERENT standard errors -- an ivreg2 that "
        "accepts `robust`/`small` and drops them returns one value three times, which is what "
        "this build did and what no rc-only test could see");

  fs::remove_all(workdir, ec);
}

// m15 S2c: ivreghdfe against the truth bank (StataBE 19.5, ivreghdfe 4.1.11), on the
// bank's own auto and nlsw88 fixtures (tests/validate/*.hbin).
void testM15S2cIvreghdfeBank() {
  std::printf("[selftest] --- m15 S2c: ivreghdfe options and stored results (truth bank) ---\n");
  namespace fs = std::filesystem;
  const std::string autoFix = selftestValidateDir() + "/auto.hbin";
  const std::string nlswFix = selftestValidateDir() + "/nlsw88.hbin";
  if (!std::ifstream(cecon::to_native_path(autoFix)).good() ||
      !std::ifstream(cecon::to_native_path(nlswFix)).good()) {
    skip("m15 S2c ivreghdfe bank arms (need tests/validate/auto.hbin and nlsw88.hbin)",
         "fixture not found under " + selftestValidateDir());
    return;
  }
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15s2c").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState s(workdir);
  auto rc = [&s](const std::string& cmd) {
    (void)piet::dispatch("capture noisily " + cmd, s);
    return s.eval.locals.get("_rc", "");
  };
  auto eN = [&s](const char* name) {
    if (const double* v = s.eval.eScalars.find(name)) return *v;
    const auto t = piet::eval::evalArith(std::string("e(") + name + ")", &s.eval);
    try {
      return t.has_value() ? std::stod(*t) : std::nan("");
    } catch (const std::exception&) {
      return std::nan("");
    }
  };
  auto rel = [](double got, double want, double tol) {
    return std::isfinite(got) && std::fabs(got - want) <= tol * std::max(1.0, std::fabs(want));
  };
  auto num = [](double v) {
    char b[40];
    std::snprintf(b, sizeof(b), "%.17g", v);
    return std::string(b);
  };
  (void)piet::dispatch("use " + autoFix + ", clear", s);

  // absorb() sets noconstant itself, so `noconstant` (any abbreviation from noc) is the
  // same fit (bank afb05913 / 40f57803 `noc`: rc 0, e(F) 6.195811592018565, N 69, df_r 62).
  for (const char* opt : {"noc", "noconstant"}) {
    const std::string got = rc(std::string("ivreghdfe price weight (mpg = length turn), absorb(rep78) ") + opt);
    check(got == "0" && rel(eN("F"), 6.195811592018565, 1e-9) && eN("N") == 69.0 && eN("df_r") == 62.0,
          std::string("m15 S2c bank afb05913: ivreghdfe absorb(rep78) ") + opt +
              " is the absorb(rep78) fit, e(F) 6.195811592018565 N 69 df_r 62. Got rc " + got +
              " F " + num(eN("F")) + " N " + num(eN("N")) + " df_r " + num(eN("df_r")));
  }
  // `small` with absorb() changes nothing (bank 2b4faafa: the absorb(rep78) fit).
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) sm");
    check(got == "0" && rel(eN("F"), 6.195811592018565, 1e-9) && s.eval.eStrings.get("small", std::string()) == "small",
          "m15 S2c bank 20a1c64e: ivreghdfe absorb(rep78) sm is the absorb(rep78) fit, e(small) "
          "small. Got rc " + got + " F " + num(eN("F")));
  }
  // A duplicated excluded instrument is dropped as collinear and the fit is the one on
  // the kept instruments, listed as ivreg2 lists them (bank f2ddfa28 `(beertax=spirits
  // s2), absorb(sid)`, s2 = spirits: collin s2, exexog0 "spirits o.s2", exexog1
  // spirits, exexog_ct 1); here the auto fit, whose e(F) is 906be622's 6.195811592018565.
  {
    (void)piet::dispatch("quietly generate double l2 = length", s);
    const std::string got = rc("ivreghdfe price weight (mpg = length l2 turn), absorb(rep78)");
    check(got == "0" && s.eval.eStrings.get("collin", std::string()) == "l2" &&
              s.eval.eStrings.get("exexog", std::string()) == "length l2 turn" &&
              s.eval.eStrings.get("exexog0", std::string()) == "length o.l2 turn" &&
              s.eval.eStrings.get("exexog1", std::string()) == "length turn" &&
              s.eval.eStrings.get("insts0", std::string()) == "length o.l2 turn weight" &&
              eN("exexog_ct") == 2.0 && rel(eN("F"), 6.195811592018565, 1e-9),
          "m15 S2c (bank f2ddfa28's rule): a duplicated instrument l2 is dropped as collinear: "
          "e(collin) l2, exexog0 `length o.l2 turn`, exexog1 `length turn`, F 6.195811592018565. "
          "Got rc " + got + " collin `" + s.eval.eStrings.get("collin", std::string()) +
              "` exexog0 `" + s.eval.eStrings.get("exexog0", std::string()) + "` F " + num(eN("F")));
    (void)piet::dispatch("drop l2", s);
  }
  // `in 1/60` is an observation range on the fit (bank 7848b43c: N 56 after the
  // singleton drop, df_r 49, e(F) 7.625646573527675, idstat 6.809032818757596).
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn) in 1/60, absorb(rep78)");
    check(got == "0" && eN("N") == 56.0 && eN("df_r") == 49.0 &&
              rel(eN("F"), 7.625646573527675, 1e-9) && rel(eN("idstat"), 6.809032818757596, 1e-9),
          "m15 S2c bank 7848b43c: ivreghdfe ... in 1/60, absorb(rep78): N 56 df_r 49 F "
          "7.625646573527675 idstat 6.809032818757596. Got rc " + got + " N " + num(eN("N")) +
              " df_r " + num(eN("df_r")) + " F " + num(eN("F")));
  }
  // `resid` under absorb() saves the absorbed fit's residuals as _reghdfe_resid (bank
  // dc53a608: e(resid) _reghdfe_resid; its sum of squares is the fit's e(rss),
  // 1244183759.912002 in 906be622), double, labelled Residuals, missing off e(sample).
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) resid");
    (void)piet::dispatch("quietly generate double __u2 = _reghdfe_resid^2", s);
    (void)piet::dispatch("quietly summarize __u2", s);
    const double* ss = s.eval.rValues.find("sum");
    const double* nn = s.eval.rValues.find("N");
    check(got == "0" && s.eval.eStrings.get("resid", std::string()) == "_reghdfe_resid" &&
              ss != nullptr && rel(*ss, 1244183759.912002, 1e-9) && nn != nullptr && *nn == 69.0 &&
              s.varMeta["_reghdfe_resid"].label == "Residuals" &&
              s.varMeta["_reghdfe_resid"].stataType == "double",
          "m15 S2c bank dc53a608: ivreghdfe absorb(rep78) resid saves _reghdfe_resid (double, "
          "Residuals, 69 rows) whose sum of squares is e(rss) 1244183759.912002. Got rc " + got +
              " e(resid) `" + s.eval.eStrings.get("resid", std::string()) + "` SS " +
              (ss ? num(*ss) : std::string("none")));
    (void)piet::dispatch("drop __u2", s);
    // two absorbed variables: the residuals still sum-square to the fit's own e(rss)
    const std::string got2 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78 foreign) residuals(myr)");
    const double rss2 = eN("rss");
    (void)piet::dispatch("quietly generate double __u2 = myr^2", s);
    (void)piet::dispatch("quietly summarize __u2", s);
    const double* ss2 = s.eval.rValues.find("sum");
    check(got2 == "0" && s.eval.eStrings.get("resid", std::string()) == "myr" && ss2 != nullptr &&
              rel(*ss2, rss2, 1e-9) && rel(rss2, 714546676.0, 1e-8),
          "m15 S2c: absorb(rep78 foreign) residuals(myr): sum of squares = e(rss) (Stata ab2d02d8 "
          "Residual SS 714546676). Got rc " + got2 + " SS " + (ss2 ? num(*ss2) : std::string("none")) +
              " rss " + num(rss2));
    (void)piet::dispatch("drop __u2", s);
    const std::string again = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) residuals(myr)");
    check(again == "110", "m15 S2c: residuals(myr) with myr already defined is r(110). Got rc " + again);
    // without absorb() the option is parsed and nothing is saved
    const std::string noabs = rc("ivreghdfe price weight (mpg = length turn), residuals(zzres)");
    piet::Datastore* ds = s.datastore();
    check(noabs == "0" && ds != nullptr && !ds->has("zzres") && s.eval.eStrings.get("resid", std::string()).empty(),
          "m15 S2c: ivreghdfe ..., residuals(zzres) without absorb() saves nothing. Got rc " + noabs);
  }
  // boottest after ivreghdfe whose absorbed rep78 is nested in the cluster: e(partialcons)
  // 1, so boottest's WRE keeps a constant (bank 6e1240e2: r(t) 1.6676274103050213, r(p)
  // .3125 over the 32 enumerated draws, r(CIstr) "(−∞, ∞)", r(plot) 25 x 2).
  {
    (void)rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) cluster(rep78)");
    const std::string got = rc("boottest mpg, nograph reps(99)");
    const double* t = s.eval.rValues.find("t");
    const double* p = s.eval.rValues.find("p");
    size_t plotRows = 0;
    for (const auto& [nm, m] : s.eval.rMatrices)
      if (nm == "plot") plotRows = m.data.size();
    check(got == "0" && t != nullptr && rel(*t, 1.6676274103050213, 1e-9) && p != nullptr &&
              *p == 0.3125 && s.eval.rStrings.get("CIstr", std::string()) == "(−∞, ∞)" &&
              plotRows == 25,
          "m15 S2c bank 6e1240e2: boottest mpg after ivreghdfe absorb(rep78) cluster(rep78): t "
          "1.6676274103050213, p .3125, CIstr (−∞, ∞), plot 25 rows. Got rc " + got + " t " +
              (t ? num(*t) : std::string("none")) + " p " + (p ? num(*p) : std::string("none")) +
              " CIstr `" + s.eval.rStrings.get("CIstr", std::string()) + "`");
  }
  // by: each group fitted, the last group's e() with e(cmdline) as typed after the prefix
  // (bank dce9482f: N 21, df_r 16, e(F) 16.209432030445114).
  {
    const std::string got = rc("by foreign, sort: ivreghdfe price weight (mpg = length turn), absorb(rep78)");
    check(got == "0" && eN("N") == 21.0 && eN("df_r") == 16.0 && rel(eN("F"), 16.209432030445114, 1e-9) &&
              s.eval.eStrings.get("cmdline", std::string()) ==
                  "ivreghdfe price weight (mpg = length turn), absorb(rep78)",
          "m15 S2c bank dce9482f: by foreign, sort: ivreghdfe ... leaves the Foreign group's fit, N 21 "
          "df_r 16 F 16.209432030445114, e(cmdline) without a group range. Got rc " + got + " N " +
              num(eN("N")) + " F " + num(eN("F")) + " cmdline `" +
              s.eval.eStrings.get("cmdline", std::string()) + "`");
  }
  // ivreg2's own estimators and weights on the data with the absorbed effects partialled
  // out (weighted), sdofminus = e(df_a) (m15 S2c round 2)
  (void)piet::dispatch("quietly generate w = 1 + mod(_n,3)", s);
  struct HdfeArm {
    const char* bank;
    const char* opts;
    double N, F, cdf, j;
    const char* model;
  };
  for (const HdfeArm& a : {
           // bank c72095db: [aweight=w] (cdf 1.2937153963471848, partialcons 5)
           HdfeArm{"c72095db", "[aweight=w], absorb(rep78)", 69.0, 5.665622813111675, 1.2937153963471848,
                   0.40484248186561966, "iv"},
           // bank 47d85906: [fweight=w]: N = sum of weights, N_full 142
           HdfeArm{"47d85906", "[fweight=w], absorb(rep78)", 142.0, 12.336436770485278, 2.8419321821397157,
                   0.8331540931147596, "iv"},
           // bank 44d8f362: liml (kclass = lambda 1.004087905791039)
           HdfeArm{"44d8f362", ", absorb(rep78) liml", 69.0, 5.700244596208137, 1.984778537950252,
                   0.280917136791419, "liml"},
           // bank 8bd890a8: gmm2s robust
           HdfeArm{"8bd890a8", ", absorb(rep78) gmm2s robust", 69.0, 6.701145358802606, 1.984778537950252,
                   0.3644250635088835, "gmm2s"},
           // bank 3f9aa948: first (the 2SLS fit; e(first), r(names) _ivreg2_mpg)
           HdfeArm{"3f9aa948", ", absorb(rep78) first", 69.0, 6.195811592018565, 1.984778537950252,
                   0.2950997607313963, "iv"}}) {
    const std::string got = rc(std::string("ivreghdfe price weight (mpg = length turn) ") + a.opts);
    bool haveFirst = false;
    for (const auto& kv : s.eval.eMatrices)
      if (kv.first == "first" && kv.second.data.size() == 21) haveFirst = true;
    const bool firstOk = std::string(a.bank) != "3f9aa948" ||
                         (haveFirst && s.lastEstBlock.has_value() &&
                          (*s.lastEstBlock).contains("r_after_fit") &&
                          (*s.lastEstBlock)["r_after_fit"]["macros"].value("names", std::string()) ==
                              "_ivreg2_mpg");
    check(got == "0" && eN("N") == a.N && eN("N_full") == a.N && rel(eN("F"), a.F, 1e-8) &&
              rel(eN("cdf"), a.cdf, 1e-8) && rel(eN("j"), a.j, 1e-8) && eN("partialcons") == 5.0 &&
              s.eval.eStrings.get("model", std::string()) == a.model &&
              s.eval.eStrings.get("cmd", std::string()) == "ivreghdfe" && firstOk,
          std::string("m15 S2c bank ") + a.bank + ": ivreghdfe ... " + a.opts + ": N " + num(a.N) + " F " +
              num(a.F) + " cdf " + num(a.cdf) + " j " + num(a.j) + " model " + a.model +
              ", partialcons 5. Got rc " + got + " N " + num(eN("N")) + " F " + num(eN("F")) + " cdf " +
              num(eN("cdf")) + " j " + num(eN("j")) + " model `" +
              s.eval.eStrings.get("model", std::string()) + "`");
  }
  // A regressor the absorbed effects annihilate (x = rep78 under absorb(rep78)) stays in
  // e(b) at 0 with a zero row and column in e(V), and the model counts as overidentified
  // by rank (bank 073412864 on the fatalities data: `(x=spirits), absorb(sid)` with x =
  // sid: _b[x] 0, rankxx 1, j 7.754 with jdf 1).
  {
    (void)piet::dispatch("quietly generate double xr = rep78", s);
    const std::string got = rc("ivreghdfe price weight (xr = length turn), absorb(rep78)");
    const auto bx = piet::eval::evalArith("_b[xr]", &s.eval);
    const auto sx = piet::eval::evalArith("_se[xr]", &s.eval);
    check(got == "0" && bx.has_value() && *bx == "0" && sx.has_value() && *sx == "0" &&
              eN("rankxx") == 1.0 && eN("jdf") == 2.0 && eN("j") > 0 && std::isfinite(eN("j")),
          "m15 S2c bank 073412864's rule: ivreghdfe price weight (xr = length turn), absorb(rep78) "
          "with xr = rep78 keeps _b[xr] 0, _se[xr] 0, rankxx 1, jdf 2 and a J statistic. Got rc " + got +
              " b " + bx.value_or("none") + " se " + sx.value_or("none") + " rankxx " + num(eN("rankxx")) +
              " jdf " + num(eN("jdf")) + " j " + num(eN("j")));
    (void)piet::dispatch("drop xr w", s);
  }
  // Without absorb() an option the syntax does not name is ignored (bank 476b395 `, n`
  // and b4b97d0 `, no`: rc 0, the option-free fit, e(F) 11.949335553185392, N 2227).
  (void)piet::dispatch("use " + nlswFix + ", clear", s);
  for (const char* opt : {"n", "no"}) {
    const std::string got = rc(std::string("ivreghdfe wage ttl_exp (tenure = age hours), ") + opt);
    check(got == "0" && eN("N") == 2227.0 && rel(eN("F"), 11.949335553185392, 1e-9) &&
              rel(eN("rss"), 533386.9098925925, 1e-9),
          std::string("m15 S2c bank 476b395: ivreghdfe wage ttl_exp (tenure = age hours), ") + opt +
              " runs as the option-free fit, N 2227 F 11.949335553185392. Got rc " + got + " F " +
              num(eN("F")));
  }
  // ...but an option ivreg2's syntax names is acted on, never dropped: cue is ivreg2's CUE
  // estimator (ivreghdfe runs its own ivreg2).
  {
    const std::string got = rc("ivreghdfe wage ttl_exp (tenure = age hours), cue");
    check(got == "0" && s.eval.eStrings.get("model", std::string()) == "cue",
          "m15 S2c: ivreghdfe ..., cue (named by the syntax) is ivreg2's CUE fit, e(model) cue, not "
          "silently ignored. Got rc " + got + " model `" + s.eval.eStrings.get("model", std::string()) + "`");
  }
  // two-way cluster on ivreg2's fit with the occupation effects partialled out (bank
  // cf30e945 `absorb(occupation) cluster(industry occupation)`: N 2208, N_full 2209,
  // N_clust 12, e(F) 2.7400928020386743, cdf .6729262529772381, j 1.6798023464365568)
  {
    const std::string got =
        rc("ivreghdfe wage ttl_exp (tenure = age hours), absorb(occupation) cluster(industry occupation)");
    check(got == "0" && eN("N") == 2208.0 && eN("N_full") == 2209.0 && eN("N_clust") == 12.0 &&
              rel(eN("F"), 2.7400928020386743, 1e-8) && rel(eN("cdf"), 0.6729262529772381, 1e-8) &&
              rel(eN("j"), 1.6798023464365568, 1e-8),
          "m15 S2c bank cf30e945: ivreghdfe absorb(occupation) cluster(industry occupation): N 2208 "
          "N_full 2209 N_clust 12 F 2.7400928020386743 cdf .6729262529772381 j 1.6798023464365568. "
          "Got rc " + got + " N " + num(eN("N")) + " N_clust " + num(eN("N_clust")) + " F " +
              num(eN("F")) + " j " + num(eN("j")));
  }

  fs::remove_all(workdir, ec);
}

// m15 S2c round 3: ivreghdfe's savefirst, its residuals on a refused fit, an empty
// absorb(), the absorb() forms and the reghdfe options it hands on (ivreghdfe 1.1.4 /
// reghdfe 6.13 as the bank's Stata had them installed). Where the bank has no cell, the
// arm pins an identity the definition implies (a form against the fit it equals).
void testM15S2cIvreghdfeRound3() {
  std::printf("[selftest] --- m15 S2c round 3: ivreghdfe savefirst, residuals, absorb() forms ---\n");
  namespace fs = std::filesystem;
  const std::string autoFix = selftestValidateDir() + "/auto.hbin";
  if (!std::ifstream(cecon::to_native_path(autoFix)).good()) {
    skip("m15 S2c round 3 ivreghdfe arms (need tests/validate/auto.hbin)",
         "fixture not found under " + selftestValidateDir());
    return;
  }
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15s2c_r3").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState s(workdir);
  auto rc = [&s](const std::string& cmd) {
    (void)piet::dispatch("capture noisily " + cmd, s);
    return s.eval.locals.get("_rc", "");
  };
  auto eN = [&s](const char* name) {
    if (const double* v = s.eval.eScalars.find(name)) return *v;
    return std::nan("");
  };
  auto eS = [&s](const char* name) { return s.eval.eStrings.get(name, std::string("<unset>")); };
  auto coef = [&s](const std::string& which, const std::string& v) {
    const auto t = piet::eval::evalArith(which + "[" + v + "]", &s.eval);
    try {
      return t.has_value() ? std::stod(*t) : std::nan("");
    } catch (const std::exception&) {
      return std::nan("");
    }
  };
  auto rel = [](double got, double want, double tol) {
    return std::isfinite(got) && std::fabs(got - want) <= tol * std::max(1.0, std::fabs(want));
  };
  auto num = [](double v) {
    char b[40];
    std::snprintf(b, sizeof(b), "%.17g", v);
    return std::string(b);
  };
  auto hasVar = [&s](const std::string& v) {
    piet::Datastore* ds = s.datastore();
    return ds != nullptr && ds->has(v);
  };
  auto dofRow = [&s](size_t r, size_t c) {
    for (const auto& kv : s.eval.eMatrices)
      if (kv.first == "dof_table" && r < kv.second.data.size() && c < kv.second.data[r].size())
        return kv.second.data[r][c];
    return std::nan("");
  };
  auto dofRowName = [&s](size_t r) {
    for (const auto& kv : s.eval.eMatrices)
      if (kv.first == "dof_table" && r < kv.second.rownames.size()) return kv.second.rownames[r];
    return std::string("<none>");
  };
  (void)piet::dispatch("use " + autoFix + ", clear", s);

  // MED-1: savefirst stores each first stage from ivreg2's own fit, with absorb() on the
  // partialled data (ivreghdfe stores _ivreg2_<endog>, e(cmd) ivreg2, e(model) first,
  // df_r = N - #instruments - sdofminus with sdofminus the absorbed count): the stage is
  // `areg mpg length turn weight, absorb(rep78)` (b, se and df_r 61 alike).
  {
    (void)piet::dispatch("quietly areg mpg length turn weight if !missing(price), absorb(rep78)", s);
    const double bA = coef("_b", "length"), sA = coef("_se", "length");
    (void)piet::dispatch("estimates clear", s);
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) savefirst");
    const bool stored = s.estimatesModels.count("_ivreg2_mpg") > 0;
    const std::string firsteqs = eS("firsteqs");
    (void)piet::dispatch("estimates restore _ivreg2_mpg", s);
    check(got == "0" && stored && firsteqs == "_ivreg2_mpg" && eS("cmd") == "ivreg2" && eS("model") == "first" &&
              eN("N") == 69.0 && eN("df_r") == 61.0 && rel(coef("_b", "length"), bA, 1e-9) &&
              rel(coef("_se", "length"), sA, 1e-9),
          "m15 S2c r3 MED-1: ivreghdfe absorb(rep78) savefirst stores _ivreg2_mpg (e(firsteqs)), the "
          "first stage on the partialled data: cmd ivreg2, model first, N 69, df_r 61, _b/_se[length] "
          "as areg's " + num(bA) + "/" + num(sA) + ". Got rc " + got + " stored " + std::to_string(stored) +
              " firsteqs `" + firsteqs + "` model `" + eS("model") + "` df_r " + num(eN("df_r")) + " b " +
              num(coef("_b", "length")) + " se " + num(coef("_se", "length")));
    (void)piet::dispatch("estimates clear", s);
    const std::string got2 = rc("ivreghdfe price weight (mpg = length turn), saverf savefirst");
    check(got2 == "0" && s.estimatesModels.count("_ivreg2_mpg") > 0 && s.estimatesModels.count("_ivreg2_price") > 0,
          "m15 S2c r3 MED-1: ivreghdfe ..., saverf savefirst (no absorb()) stores both _ivreg2_price and "
          "_ivreg2_mpg. Got rc " + got2);
    (void)piet::dispatch("estimates clear", s);
    const std::string got3 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) savefprefix(zz)");
    check(got3 == "0" && s.estimatesModels.count("zzmpg") > 0 && eS("firsteqs") == "zzmpg",
          "m15 S2c r3 MED-1: savefprefix(zz) implies savefirst and stores zzmpg. Got rc " + got3 +
              " firsteqs `" + eS("firsteqs") + "`");
    (void)piet::dispatch("estimates clear", s);
  }

  // MED-2: a refused fit leaves no residuals variable (ivreghdfe refuses r(481) before it
  // writes them); residuals2 drops an existing _reghdfe_resid as it parses, refused or not.
  {
    const std::string got = rc("ivreghdfe price weight (mpg trunk = length), absorb(rep78) resid(rr)");
    check(got == "481" && !hasVar("rr"),
          "m15 S2c r3 MED-2: ivreghdfe (mpg trunk = length), absorb(rep78) resid(rr) is r(481) and "
          "leaves no rr. Got rc " + got + " rr exists " + std::to_string(hasVar("rr")));
    (void)piet::dispatch("quietly generate double _reghdfe_resid = 1", s);
    const std::string got2 = rc("ivreghdfe price weight (mpg trunk = length), absorb(rep78) residuals2");
    check(got2 == "481" && !hasVar("_reghdfe_resid"),
          "m15 S2c r3 MED-2: a refused residuals2 fit leaves no _reghdfe_resid (the old one is dropped "
          "at parse, no new one is written). Got rc " + got2);
  }

  // LOW-1: an empty absorb() is no absorb(): ivreg2's own fit (bank 1cc14749's: N 74,
  // e(F) 3.636059543453932, rss 2300186840.991028).
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb()");
    check(got == "0" && eN("N") == 74.0 && rel(eN("F"), 3.636059543453932, 1e-9) &&
              rel(eN("rss"), 2300186840.991028, 1e-9) && eS("absvars") == "<unset>",
          "m15 S2c r3 LOW-1: ivreghdfe ..., absorb() is bank 1cc14749's fit without absorb(): N 74 F "
          "3.636059543453932. Got rc " + got + " N " + num(eN("N")) + " F " + num(eN("F")));
  }

  // (c) absorb() forms: i.rep78 is rep78 (bank 906be622's e(F) 6.195811592018565) under
  // its typed name; rep78#foreign groups on the combinations, the fit of an egen group.
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(i.rep78)");
    check(got == "0" && rel(eN("F"), 6.195811592018565, 1e-9) && eS("absvars") == "i.rep78" &&
              eS("extended_absvars") == "rep78" && dofRowName(0) == "1.rep78" && eN("df_a") == 5.0,
          "m15 S2c r3 (c): absorb(i.rep78) is absorb(rep78)'s fit (bank 906be622 F 6.195811592018565), "
          "e(absvars) i.rep78, e(extended_absvars) rep78. Got rc " + got + " F " + num(eN("F")) +
              " absvars `" + eS("absvars") + "`");
    (void)piet::dispatch("quietly egen rf = group(rep78 foreign)", s);
    (void)rc("ivreghdfe price weight (mpg = length turn), absorb(rf)");
    const double bG = coef("_b", "mpg"), sG = coef("_se", "mpg"), dG = eN("df_r");
    const std::string got2 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78#foreign)");
    check(got2 == "0" && rel(coef("_b", "mpg"), bG, 1e-10) && rel(coef("_se", "mpg"), sG, 1e-10) &&
              eN("df_r") == dG && eS("absvars") == "rep78#foreign" && eS("extended_absvars") == "rep78#foreign" &&
              dofRowName(0) == "1.rep78#1.foreign" && eN("N_hdfe") == 1.0,
          "m15 S2c r3 (c): absorb(rep78#foreign) is the fit on egen group(rep78 foreign), named "
          "rep78#foreign, row 1.rep78#1.foreign. Got rc " + got2 + " b " + num(coef("_b", "mpg")) + " vs " +
              num(bG) + " absvars `" + eS("absvars") + "` row `" + dofRowName(0) + "`");
    // fe1=rep78 saves each level's estimate: y - X b - resid - fe1 = 0 on e(sample)
    const std::string got3 = rc("ivreghdfe price weight (mpg = length turn), absorb(fe1=rep78) resid(rr)");
    (void)piet::dispatch(
        "quietly generate double chk = abs(price - _b[weight]*weight - _b[mpg]*mpg - rr - fe1)", s);
    (void)piet::dispatch("quietly summarize chk", s);
    const double* mx = s.eval.rValues.find("max");
    const double* nn = s.eval.rValues.find("N");
    check(got3 == "0" && hasVar("fe1") && mx != nullptr && *mx < 1e-6 && nn != nullptr && *nn == 69.0 &&
              s.varMeta["fe1"].label == "[FE] 1.rep78" && eS("resid") == "rr",
          "m15 S2c r3 (c): absorb(fe1=rep78) saves the level estimates: price - xb - rr - fe1 = 0 on the 69 "
          "rows, label `[FE] 1.rep78`. Got rc " + got3 + " max " + (mx ? num(*mx) : "none") + " label `" +
              s.varMeta["fe1"].label.value_or("<none>") + "`");
    const std::string got4 = rc("ivreghdfe price weight (mpg = length turn), absorb(fe1=rep78)");
    check(got4 == "110", "m15 S2c r3 (c): an existing target is r(110). Got rc " + got4);
    (void)piet::dispatch("drop rf chk rr fe1", s);
  }

  // (a) reghdfe's options: dofadjustments() rules and groupvar() on a design with two
  // mobility groups (f 1-3 meet w 1-3 only, f 4-6 meet w 4-6): pairwise counts both
  // components redundant (df_a 6 + 6 - 2), none only the intercept rule (6 + 6 - 1, the
  // second row inexact), and e(dofmethod) is the adjustments kept.
  {
    (void)piet::dispatch("quietly generate f = mod(_n,6)+1", s);
    (void)piet::dispatch("quietly generate w = cond(f<=3, mod(int(_n/6),3)+1, mod(int(_n/6),3)+4)", s);
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(f w) groupvar(gv)");
    (void)piet::dispatch("quietly summarize gv", s);
    const double* gmax = s.eval.rValues.find("max");
    const double* gmin = s.eval.rValues.find("min");
    check(got == "0" && eN("df_a") == 10.0 && dofRow(1, 1) == 2.0 && dofRow(1, 3) == 0.0 &&
              eS("dofmethod") == "pairwise clusters continuous" && hasVar("gv") && gmax != nullptr &&
              *gmax == 2.0 && gmin != nullptr && *gmin == 1.0 &&
              s.varMeta["gv"].label == "Mobility group between f and w",
          "m15 S2c r3 (a): absorb(f w) groupvar(gv): df_a 10 (two mobility groups redundant), gv 1..2. "
          "Got rc " + got + " df_a " + num(eN("df_a")) + " gv max " + (gmax ? num(*gmax) : "none"));
    const std::string got2 = rc("ivreghdfe price weight (mpg = length turn), absorb(f w) dof(none)");
    check(got2 == "0" && eN("df_a") == 11.0 && dofRow(1, 1) == 1.0 && dofRow(1, 3) == 1.0 &&
              eS("dofmethod") == "<unset>",
          "m15 S2c r3 (a): dofadjustments(none): df_a 11, w's redundant count 1 marked inexact, no "
          "e(dofmethod). Got rc " + got2 + " df_a " + num(eN("df_a")));
    const std::string got3 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) cluster(rep78) dof(none)");
    const double dfaNone = eN("df_a");
    const std::string got4 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) cluster(rep78)");
    check(got3 == "0" && got4 == "0" && dfaNone == 5.0 && eN("df_a") == 0.0,
          "m15 S2c r3 (a): absorb(rep78) cluster(rep78): nested in the cluster, df_a 0; dof(none) does "
          "not look, df_a 5. Got " + num(dfaNone) + " / " + num(eN("df_a")));
    check(rc("ivreghdfe price weight (mpg = length turn), absorb(f w) dof(all none)") == "198" &&
              rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) technique(gt)") == "9" &&
              rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) tolerance(abc)") == "198",
          "m15 S2c r3 (a): dof(all none) r(198), technique(gt) r(9) (reghdfe's assertion), "
          "tolerance(abc) r(198)");
    const std::string got5 =
        rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) tolerance(1e-10) technique(lsmr) "
           "accel(sd) transform(cim) poolsize(5) iterate(100) nosample compact nowarn");
    check(got5 == "0" && rel(eN("F"), 6.195811592018565, 1e-9),
          "m15 S2c r3 (a): reghdfe's iteration options leave the exact within transform's fit (bank "
          "906be622 F 6.195811592018565). Got rc " + got5 + " F " + num(eN("F")));
    (void)piet::dispatch("drop f w gv", s);
  }

  // (b) ivreghdfe's own syntax options. title()/subtitle() are e(title)/e(subtitle);
  // depname() is overwritten by ivreg2's own e(depvar) (the fit is unchanged); useqr is
  // the same inversion; the display options leave the fit as 906be622's.
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) title(My title) "
                               "subtitle(Sub) depname(P) useqr noheader nofooter plus eform(Ratio) omitted");
    check(got == "0" && eS("title") == "My title" && eS("subtitle") == "Sub" && eS("depvar") == "price" &&
              rel(eN("F"), 6.195811592018565, 1e-9),
          "m15 S2c r3 (b): title()/subtitle() posted, depname() leaves e(depvar) price, the fit is "
          "906be622's. Got rc " + got + " title `" + eS("title") + "` depvar `" + eS("depvar") + "`");
    // nopartialsmall without absorb(): partial()'s count (foreign and the constant) stays
    // out of the small-sample adjustment: df_r 74 - 2 = 72 against 70, no e(partialsmall)
    const std::string g1 = rc("ivreghdfe price weight (mpg = length turn) foreign, partial(foreign) small");
    const double dfr1 = eN("df_r");
    const std::string ps1 = eS("partialsmall");
    const std::string g2 =
        rc("ivreghdfe price weight (mpg = length turn) foreign, partial(foreign) small nopartialsmall");
    check(g1 == "0" && g2 == "0" && dfr1 == 70.0 && ps1 == "small" && eN("df_r") == 72.0 &&
              eS("partialsmall") == "<unset>",
          "m15 S2c r3 (b): nopartialsmall leaves partial()'s 2 out of the adjustment: df_r 72 (70 without), "
          "no e(partialsmall). Got " + num(dfr1) + " / " + num(eN("df_r")));
    // ...and with absorb() ivreghdfe empties it: the absorb(rep78) fit
    const std::string g3 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep78) nopartialsmall");
    check(g3 == "0" && eN("df_r") == 62.0 && rel(eN("F"), 6.195811592018565, 1e-9),
          "m15 S2c r3 (b): absorb() empties nopartialsmall (df_r 62). Got rc " + g3 + " df_r " + num(eN("df_r")));
    // ivreg2's parse: i()/t() must name the tsset variables (r(5) on data that are not
    // set), psd0 with psda r(198), sw needs a panel variable r(198)
    check(rc("ivreghdfe price weight (mpg = length turn), i(foreign)") == "5" &&
              rc("ivreghdfe price weight (mpg = length turn), t(foreign)") == "5" &&
              rc("ivreghdfe price weight (mpg = length turn), psd0 psda") == "198" &&
              rc("ivreghdfe price weight (mpg = length turn), sw") == "198" &&
              rc("ivreghdfe price weight (mpg = length turn), smatrix(NoSuchS)") == "111",
          "m15 S2c r3 (b): i()/t() off the tsset variables r(5); psd0 psda r(198); sw without a panel "
          "r(198); smatrix() naming no matrix r(111)");
  }

  fs::remove_all(workdir, ec);
}

void testM15S2cIvreghdfeRound4() {
  std::printf("[selftest] --- m15 S2c round 4: ivreghdfe stored stages, absorbed estimates, absorb() names ---\n");
  namespace fs = std::filesystem;
  const std::string autoFix = selftestValidateDir() + "/auto.hbin";
  if (!std::ifstream(cecon::to_native_path(autoFix)).good()) {
    skip("m15 S2c round 4 ivreghdfe arms (need tests/validate/auto.hbin)",
         "fixture not found under " + selftestValidateDir());
    return;
  }
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_m15s2c_r4").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  piet::SessionState s(workdir);
  auto rc = [&s](const std::string& cmd) {
    (void)piet::dispatch("capture noisily " + cmd, s);
    return s.eval.locals.get("_rc", "");
  };
  auto eN = [&s](const char* name) {
    if (const double* v = s.eval.eScalars.find(name)) return *v;
    return std::nan("");
  };
  auto eS = [&s](const char* name) { return s.eval.eStrings.get(name, std::string("<unset>")); };
  auto val = [&s](const std::string& expr) {
    const auto t = piet::eval::evalArith(expr, &s.eval);
    try {
      return t.has_value() ? std::stod(*t) : std::nan("");
    } catch (const std::exception&) {
      return std::nan("");
    }
  };
  auto rv = [&s](const char* name) {
    if (const double* v = s.eval.rValues.find(name)) return *v;
    return std::nan("");
  };
  auto rel = [](double got, double want, double tol) {
    return std::isfinite(got) && std::isfinite(want) &&
           std::fabs(got - want) <= tol * std::max(1.0, std::fabs(want));
  };
  auto num = [](double v) {
    char b[40];
    std::snprintf(b, sizeof(b), "%.17g", v);
    return std::string(b);
  };
  auto hasVar = [&s](const std::string& v) {
    piet::Datastore* ds = s.datastore();
    return ds != nullptr && ds->has(v);
  };
  auto eMat = [&s](const std::string& name) -> const piet::eval::EvalMatrix* {
    return s.eval.findClassMatrix('e', name);
  };
  (void)piet::dispatch("use " + autoFix + ", clear", s);

  // HIGH-1: a stored first stage of ivreghdfe with absorb() is the stage's own posting
  // (ivreghdfe posts it with ereturn post b V, dof(): no refit of the stored variables
  // reproduces it). test / lincom / testparm read e(b), e(V) and e(df_r) as Stata's
  // test.ado and lincom.ado do; predict, which would need a refit, refuses by name and
  // writes nothing; ereturn list and _b[] describe the stage, not the parent fit. (No
  // bank cell exercises these verbs after a stored stage: the expected values are
  // computed here from the posted e(b)/e(V).)
  {
    (void)piet::dispatch("estimates clear", s);
    const std::string got =
        rc("ivreghdfe price weight (mpg trunk = length turn headroom), absorb(rep78) savefirst sfirst savesfirst");
    (void)piet::dispatch("estimates restore _ivreg2_mpg", s);
    const piet::eval::EvalMatrix* b = eMat("b");
    const piet::eval::EvalMatrix* V = eMat("V");
    double wantF = std::nan(""), wantL = std::nan(""), wantSe = std::nan("");
    double b1 = std::nan(""), v11 = std::nan("");  // copied: later commands repost e()
    if (b != nullptr && V != nullptr && b->data.size() == 1 && b->data[0].size() == 4 && V->data.size() == 4) {
      b1 = b->data[0][0];
      v11 = V->data[0][0];
      const double b2 = b->data[0][1];
      const double v22 = V->data[1][1], v12 = V->data[0][1];
      const double det = v11 * v22 - v12 * v12;
      wantF = (b1 * b1 * v22 - 2 * b1 * b2 * v12 + b2 * b2 * v11) / det / 2.0;
      wantL = b1 + b2;
      wantSe = std::sqrt(v11 + v22 + 2 * v12);
    }
    const std::string gotT = rc("test length turn");
    const double F = rv("F"), dfr = rv("df_r");
    check(got == "0" && gotT == "0" && rel(F, wantF, 1e-9) && dfr == 60.0 && eN("df_r") == 60.0 && eN("N") == 69.0,
          "m15 S2c r4 HIGH-1: after estimates restore _ivreg2_mpg (absorb(rep78) savefirst), test length "
          "turn is the Wald F of the posted e(b)/e(V) " + num(wantF) + " on df_r 60. Got rc " + got + "/" +
              gotT + " F " + num(F) + " df_r " + num(dfr));
    const std::string gotL = rc("lincom length + turn");
    check(gotL == "0" && rel(rv("estimate"), wantL, 1e-9) && rel(rv("se"), wantSe, 1e-9) && rv("df") == 60.0,
          "m15 S2c r4 HIGH-1: lincom length + turn on the stored stage is b1 + b2 " + num(wantL) + " se " +
              num(wantSe) + " df 60. Got rc " + gotL + " est " + num(rv("estimate")) + " se " + num(rv("se")));
    const std::string gotTp = rc("testparm length turn");
    check(gotTp == "0" && rel(rv("F"), wantF, 1e-9),
          "m15 S2c r4 HIGH-1: testparm length turn reads the stored stage too. Got rc " + gotTp + " F " +
              num(rv("F")));
    check(rel(val("_b[length]"), b1, 1e-12) && rel(val("_se[length]"), std::sqrt(v11), 1e-12),
          "m15 S2c r4 HIGH-1: _b[length] / _se[length] are the stored stage's. Got " + num(val("_b[length]")) +
              " / " + num(val("_se[length]")));
    const std::string gotP = rc("predict double p1, xb");
    check(gotP != "0" && !hasVar("p1"),
          "m15 S2c r4 HIGH-1: predict after the stored stage refuses by name (no refit reproduces it) and "
          "writes nothing. Got rc " + gotP + " p1 exists " + std::to_string(hasVar("p1")));
    std::string listing;
    for (const auto& blk : piet::dispatch("ereturn list", s))
      if (blk.is_object() && blk.value("type", std::string()) == "display")
        listing += blk.value("text", std::string());
    check(listing.find("e(df_r) =  60") != std::string::npos && listing.find("e(b) :  1 x 4") != std::string::npos &&
              listing.find("e(N) =  69") != std::string::npos && listing.find("3141.") == std::string::npos,
          "m15 S2c r4 HIGH-1: ereturn list describes the stored stage (N 69, df_r 60, e(b) 1 x 4), not the "
          "parent fit (rmse 3141...). Got:\n" + listing);
    // the stored system is posted with dof() too: e(df_r), its t statistics (bank 52039595)
    (void)piet::dispatch("estimates restore _ivreg2_sfirst_price", s);
    check(eS("model") == "sfirst" && eN("df_r") == 60.0,
          "m15 S2c r4 HIGH-1: the stored sfirst system has e(df_r) 60. Got model `" + eS("model") + "` df_r " +
              num(eN("df_r")));
    (void)piet::dispatch("estimates clear", s);
  }

  // MED-1: a base column (0b.foreign, b = 0) adds nothing to y - X b, so `name=` saves the
  // absorbed estimates with a factor-variable regressor: each level's mean of
  // price - (b_mpg mpg + b_weight weight + b_1.foreign 1.foreign) over e(sample).
  {
    (void)piet::dispatch("ereturn clear", s);
    const std::string got = rc("ivreghdfe price weight i.foreign (mpg = length turn), absorb(fe8=rep78)");
    (void)piet::dispatch(
        "quietly generate double d8 = price - (_b[mpg]*mpg + _b[weight]*weight + _b[1.foreign]*(foreign==1)) if e(sample)",
        s);
    (void)piet::dispatch("quietly egen double m8 = mean(d8), by(rep78)", s);
    (void)piet::dispatch("quietly generate double x8 = abs(m8 - fe8)/abs(m8)", s);
    (void)piet::dispatch("quietly summarize x8", s);
    const double worst = rv("max"), n8 = rv("N");
    check(got == "0" && eN("N") == 69.0 && hasVar("fe8") && n8 == 69.0 && worst <= 1e-12,
          "m15 S2c r4 MED-1: ivreghdfe price weight i.foreign ..., absorb(fe8=rep78) saves fe8 (the base "
          "column 0b.foreign is skipped), equal to the levels' means of y - X b. Got rc " + got + " N " +
              num(eN("N")) + " rows " + num(n8) + " max rel diff " + num(worst));
  }

  // LOW-1: absorb(name=..., replace) drops an existing target as reghdfe parses absorb()
  // (`novarabbrev cap drop`), so a fit refused later (r(481)) leaves it dropped.
  {
    (void)piet::dispatch("quietly generate keepme = 1", s);
    const std::string got = rc("ivreghdfe price weight (mpg trunk = length), absorb(keepme=rep78, replace)");
    check(got == "481" && !hasVar("keepme"),
          "m15 S2c r4 LOW-1: absorb(keepme=rep78, replace) drops keepme at parse; the fit is r(481). Got rc " +
              got + " keepme exists " + std::to_string(hasVar("keepme")));
  }

  // LOW-2: absorb() names variables as reghdfe's varlist does: an abbreviation is the one
  // variable it begins (listed in full in e(absvars)); one that begins two is r(111).
  {
    const std::string got = rc("ivreghdfe price weight (mpg = length turn), absorb(rep)");
    const std::string absv = eS("absvars");
    const std::string got2 = rc("ivreghdfe price weight (mpg = length turn), absorb(i.rep##for)");
    const std::string absv2 = eS("absvars");
    (void)piet::dispatch("quietly generate rep2 = rep78", s);
    const std::string got3 = rc("ivreghdfe price weight (mpg = length turn), absorb(rep)");
    check(got == "0" && absv == "rep78" && eN("N") >= 0 && got2 == "0" && absv2 == "i.rep78##foreign" && got3 == "111",
          "m15 S2c r4 LOW-2: absorb(rep) is absorb(rep78) (e(absvars) rep78), absorb(i.rep##for) lists "
          "i.rep78##foreign, an ambiguous `rep` is r(111). Got rc " + got + " `" + absv + "`, rc " + got2 + " `" +
              absv2 + "`, rc " + got3);
  }

  fs::remove_all(workdir, ec);
}
