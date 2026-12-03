// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// nl (estimation/nl_estimation.cpp; the engine's nl_fit_stata, src/estimators/nlgmm.h)
// against the 2026-11-10 StataBE 19.5 truth bank on auto.dta; each arm names its cell.
//
// The estimate: Stata's nl stops at the first iterate its rule accepts (vtol 1e-7);
// PIET runs that iteration (the optimizer's step shell, so e(ic) / e(converged) are
// Stata's own) and then carries the fit on to the least-squares minimum (user ruling
// R2, 2026-11-25; nl_estimation.cpp kNlPolishToMinimum). Every e(b) / e(V) / r(table)
// literal below that the polish moves is PIET's minimum, not Stata's value, and says
// so. On `nl (mpg = {b0=40}*exp({b1=-0.0003}*weight))`
// Stata's iterate 3 is b0 50.394534624022796, the minimum 50.39461120929523 (Gauss-Newton
// on the analytic derivative to machine precision, lane scratch py/exact.py): the arms
// pin the minimum, Stata's count, and the quantities the gap leaves alone (the residual
// SS is flat at the minimum). Covariances that move with b are held to the gap's size.
#include "selftest_feature_cases.h"
#include "selftest_support.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "io/win_compat.h"
#include "piet/dispatcher.h"
#include "piet/display_hardening.h"  // evalScalarExpr: regress's _b[] / _se[]
#include "piet/eval/errors.h"
#include "piet/session_state.h"

using piet::selftest::check;
using piet::selftest::skip;

void testNlEstimation() {
  std::printf("[selftest] --- nl: Stata's forms, VCEs, weights and e() (vs-stata bank) ---\n");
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
    skip("nl vs the bank", "auto fixture not found at " + autoDta);
    return;
  }
  const std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_nl").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);

  struct Fit {
    std::string rc = "0";
    piet::SessionState s;
    explicit Fit(const std::string& wd) : s(wd) {}
    double S(const char* n) {
      const double* v = s.eval.eScalars.find(n);
      return v ? *v : std::nan("");
    }
    std::string M(const char* n) {
      const std::string* v = s.eval.eStrings.find(n);
      return v ? *v : std::string("<absent>");
    }
    double X(const char* n, size_t r, size_t c) {
      for (const auto& kv : s.eval.eMatrices)
        if (kv.first == n && r < kv.second.data.size() && c < kv.second.data[r].size())
          return kv.second.data[r][c];
      return std::nan("");
    }
  };
  auto fit = [&](const std::string& line) {
    auto f = std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", f->s);
    for (const auto& b : piet::dispatch(line, f->s))
      if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    return f;
  };
  auto near = [](double got, double want, double rtol) {
    return std::isfinite(got) && std::fabs(got - want) <= rtol * std::fabs(want);
  };
  const std::string kExp = "nl (mpg = {b0=40}*exp({b1=-0.0003}*weight))";

  {  // c8889a7a22cf9115: the base model
    auto f = fit(kExp);
    check(f->rc == "0", "nl base (c8889a7a) fits at rc 0. Got " + f->rc);
    check(f->S("ic") == 3 && f->S("converged") == 1,
          "nl base (c8889a7a): e(ic) 3 and e(converged) 1 as Stata's rule counts them (R2)");
    check(near(f->X("b", 0, 0), 50.39461120929523, 1e-9),
          "nl base (c8889a7a): e(b)[1,1] is the least-squares minimum 50.39461120929523 (Stata's "
          "iterate 3: 50.394534624022796)");
    check(near(f->S("rss"), 805.9780283714034, 1e-9) && near(f->S("ll"), -193.35713284443995, 1e-9) &&
              near(f->S("dev"), 386.7142656888799, 1e-9) && f->S("tss") == 36008 &&
              f->S("df_r") == 72 && f->S("rank") == 2 && f->S("N") == 74,
          "nl base (c8889a7a): e(rss) e(ll) e(dev) e(tss) e(df_r) e(rank) e(N) as Stata's");
    check(f->S("epsilon") == 6.055454452393348e-06,
          "nl base (c8889a7a): e(epsilon) is Mata's epsilon(1)^(1/3), 6.055454452393348e-06 bit for bit");
    check(near(f->X("V", 0, 0), 12.336643553162803, 5e-6),
          "nl base (c8889a7a): e(V)[1,1] (gnr) within the R2 gap of Stata's 12.336643553162803");
    check(f->M("sexp") == "{b0}*exp({b1}*weight)" && f->M("params") == "b0 b1" &&
              f->M("type") == "sexpress" && f->M("vce") == "gnr" && f->M("covariates") == "weight" &&
              f->M("varlist") == "weight" && f->M("predict") == "nl_p" &&
              f->M("marginsok") == "default Yhat" && f->M("marginsprop") == "noeb minus allcons",
          "nl base (c8889a7a): e(sexp) e(params) e(type) e(vce) e(covariates) e(varlist) e(predict) "
          "e(marginsok) e(marginsprop) as Stata posts them");
  }
  {  // 35dc503eb868e703: vce(cluster rep78)
    auto f = fit(kExp + ", vce(cluster rep78)");
    check(f->rc == "0" && f->S("N") == 69 && f->S("N_clust") == 5 && f->S("df_r") == 4 &&
              f->S("df_t") == 5 && f->S("ic") == 4 && f->M("vcetype") == "Robust" &&
              f->M("clustvar") == "rep78",
          "nl vce(cluster) (35dc503e): e(N) 69, e(N_clust) 5, e(df_r) 4, e(df_t) 5, e(ic) 4");
    check(near(f->X("V", 0, 0), 81.94216671908391, 1e-6) && near(f->X("b", 0, 0), 50.03101076903007, 1e-7) &&
              near(f->S("r2_a"), 0.9709866701811877, 1e-9),
          "nl vce(cluster) (35dc503e): e(V)[1,1] = (J'J)^-1 S (J'J)^-1 G/(G-1) (N-1)/(N-k), "
          "e(b), e(r2_a) on G and G-1");
  }
  {  // ec8cce64a224ded5 [fweight=trunk], 358512a7728ae235 [iweight=trunk]
    for (const char* wt : {"fweight", "iweight"}) {
      auto f = fit(kExp + " [" + wt + "=trunk]");
      check(f->rc == "0" && f->S("N") == 1018 && f->S("sum_w") == 1018 && f->S("ic") == 4 &&
                near(f->S("rss"), 10479.94675617469, 1e-9) && near(f->X("V", 0, 0), 0.8723610158826965, 1e-6),
            std::string("nl [") + wt + "=] (ec8cce64 / 358512a7): N the weight sum 1018, e(rss), e(V)[1,1]");
    }
  }
  {  // 400a322e288b81e3 [aweight=trunk]: the TSS on the raw weights
    auto f = fit(kExp + " [aweight=trunk]");
    check(f->rc == "0" && f->S("tss") == 449716 && near(f->S("mss"), 448954.19640475744, 1e-9) &&
              near(f->S("r2"), 0.9983060340409446, 1e-9) && f->S("sum_w") == 1018 && f->S("N") == 74,
          "nl [aweight=] (400a322e): e(tss) 449716, e(mss), e(r2), e(sum_w) 1018, e(N) 74");
  }
  {  // f81d642d0627926e [pweight=trunk]: the robust VCE and the model-based one
    auto f = fit(kExp + " [pweight=trunk]");
    check(f->rc == "0" && f->M("vce") == "robust" && near(f->S("tss"), 32690.554027504913, 1e-9) &&
              near(f->X("V", 0, 0), 21.875927615867013, 1e-6) &&
              near(f->X("V_modelbased", 0, 0), 0.08457283350258804, 1e-6),
          "nl [pweight=] (f81d642d): e(vce) robust, e(tss), e(V)[1,1], e(V_modelbased)[1,1]");
  }
  {  // 127cb62b3ed54d05 lnlsq(0)
    auto f = fit(kExp + ", lnlsq(0)");
    check(f->rc == "0" && near(f->S("gm_2"), 423.71926496533376, 1e-9) &&
              near(f->X("b", 0, 0), 48.34187671836724, 1e-9) && f->S("cons_j") == 1 &&
              f->S("df_m") == 1 && near(f->S("rss"), 599.9504254919192, 1e-9) && f->S("log_t") == 1 &&
              f->S("lnlsq") == 0,
          "nl lnlsq(0) (127cb62b): e(gm_2), e(b), e(cons_j) 1, e(df_m) 1, e(rss), e(log_t), e(lnlsq)");
  }
  {  // f940e7c91aff06f3 robust, 811cc8c818e3fdb5 vce(hc3)
    auto r = fit(kExp + ", robust");
    check(r->rc == "0" && r->M("vcetype") == "Robust" && near(r->X("V", 0, 0), 17.947140163278647, 5e-6) &&
              near(r->X("V_modelbased", 0, 0), 1.102062717047681, 5e-6),
          "nl robust (f940e7c9): the sandwich times N/(N-k), within the R2 gap");
    auto h = fit(kExp + ", vce(hc3)");
    check(h->rc == "0" && h->M("vcetype") == "Robust HC3" && h->M("vce") == "hc3" &&
              near(h->X("V", 0, 0), 18.97798362588789, 5e-6),
          "nl vce(hc3) (811cc8c8): e^2/(1-h)^2, no further factor, within the R2 gap");
  }
  {  // 9fef9a9777591d77 a linear combination; 1dd4d1d0ca9b71c5 with a second constant
    auto f = fit("nl (price = {xb: mpg weight})");
    check(f->rc == "0" && near(f->X("b", 0, 0), -49.51222066635614, 1e-8) &&
              near(f->X("b", 0, 2), 1946.0686679648943, 1e-8) && f->M("params") == "mpg weight _cons" &&
              f->M("sexp") == "{xb:}" && f->M("expr_xb") == "{xb:mpg weight}" && f->S("k_expr") == 1 &&
              f->S("cons_j") == 3 && f->S("ic") == 3,
          "nl {xb: mpg weight} (9fef9a97): the OLS fit, e(params) with _cons, e(sexp) {xb:}, e(ic) 3");
    auto c = fit("nl (price = {xb: mpg weight} + {b0})");
    check(c->rc == "430", "nl {xb:...} + {b0} (1dd4d1d0): collinear constants never converge, r(430). Got " + c->rc);
  }
  {  // 553f2b7bd35100cb log4, 59dd692f487b3b45 exp2
    auto l = fit("nl log4: mpg weight");
    check(l->rc == "430", "nl log4: (553f2b7b): 300 iterations without convergence, r(430). Got " + l->rc);
    auto e = fit("nl exp2: mpg weight");
    check(e->rc == "0" && e->X("init", 0, 0) == 48.34188 && e->X("init", 0, 1) == 0.9997173 &&
              e->M("type") == "sexpprog" && e->M("sexp") == "{b1}*{b2}^weight" &&
              e->M("title") == "2-parameter exp. growth curve, mpg = b1*b2^weight",
          "nl exp2: (59dd692f): nlexp2's initial values at %9.0g, e(type) sexpprog, e(sexp), e(title)");
  }
  {  // 21dd59c92383dc62 vce(c rep78); d7c6e5a98183641b variables(); 8dc2f807dd485d11 in
    auto v = fit(kExp + ", vce(c rep78)");
    check(v->rc == "198", "nl vce(c rep78) (21dd59c9): vcetype c not allowed, r(198). Got " + v->rc);
    auto m = fit(kExp + " if rep78<., variables(weight rep78)");
    check(m->rc == "0" && m->S("N") == 69 && m->M("varlist") == "rep78 weight" &&
              m->M("covariates") == "weight",
          "nl variables() (d7c6e5a9): e(N) 69, e(varlist) rep78 weight, e(covariates) weight");
    auto i = fit(kExp + " in 1/50");
    check(i->rc == "0" && i->S("N") == 50, "nl in 1/50 (8dc2f807): e(N) 50");
  }

  // ---- round 2: Stata's iteration (the optimizer's step shell) -----------------
  {  // 576dbe12b7ded811 ln(0), b54ff2f795f66d6d / 368586f1dfb55112 lnl(0), 127cb62b3ed54d05 lnlsq(0)
    for (const char* o : {"ln(0)", "lnl(0)", "lnls(0)", "lnlsq(0)"}) {
      auto f = fit(kExp + ", " + o);
      check(f->rc == "0" && f->S("ic") == 3 && f->S("converged") == 1,
            std::string("nl ") + o + " (576dbe12 / b54ff2f7 / 368586f1 / 127cb62b): e(ic) 3, e(converged) 1 -- "
            "the improving step is run on by 1/8 of itself (603.34213 at iteration 1)");
    }
  }
  {  // 59dd692f487b3b45 exp2, 3d0e9bfcccfbca7a exp2a, 67d46fff8513d4f5 exp3
    auto e2 = fit("nl exp2: mpg weight");
    check(e2->rc == "0" && e2->S("ic") == 3 && e2->S("converged") == 1,
          "nl exp2: (59dd692f): e(ic) 3, e(converged) 1 (R2: e(b) is PIET's minimum)");
    auto e2a = fit("nl exp2a: mpg weight");
    check(e2a->rc == "0" && e2a->S("ic") == 4 && e2a->S("converged") == 1 && e2a->S("rank") == 1 &&
              e2a->S("cons_j") == 1 && e2a->X("init", 0, 0) == 10.90909 && e2a->X("init", 0, 1) == 0.9993024,
          "nl exp2a: (3d0e9bfc): rc 0, e(ic) 4, e(converged) 1, e(rank) 1, e(cons_j) 1, e(init) 10.90909 .9993024 "
          "-- b2's derivative column is exactly zero there and is held, not 'not concave'. Got rc " + e2a->rc);
    check(near(e2a->X("b", 0, 0), 21.297297297297298, 1e-13),
          "nl exp2a: (3d0e9bfc): e(b)[1,1] is mean(mpg), 21.297297297297298 (Stata's bits are 0.73 ulp off)");
    auto e3 = fit("nl exp3: mpg weight");
    check(e3->rc == "0" && e3->S("ic") == 5 && e3->S("converged") == 1,
          "nl exp3: (67d46fff): e(ic) 5, e(converged) 1 (R2: e(b) is PIET's minimum)");
  }
  {  // 553f2b7bd35100cb log4: r(430) after posting every result and drawing the table
    auto f = fit("nl log4: mpg weight");
    check(f->rc == "430" && f->S("ic") == 300 && f->S("converged") == 0 && f->M("params") == "b0 b1 b2 b3" &&
              f->S("k") == 4 && f->M("cmd") == "nl" && f->M("type") == "sexpprog" &&
              f->M("title") == "4-parameter logistic function, mpg = b0 + b1/(1 + exp(-b2*(weight - b3)))" &&
              f->X("init", 0, 2) == -0.0009891,
          "nl log4: (553f2b7b): r(430) with e() complete -- e(ic) 300, e(converged) 0, e(params), e(k), "
          "e(title), e(init) -.0009891. Got rc " + f->rc);
  }
  {  // iterate(): nl.ado's rule (no bank cell): a non-negative integer, else r(198);
     // a run that took steps without converging posts everything, then r(430);
     // iterate(0) ends rc 0 with e(converged) 0
    check(fit(kExp + ", iterate(2.5)")->rc == "198" && fit(kExp + ", iterate(-1)")->rc == "198" &&
              fit(kExp + ", iterate(abc)")->rc == "198",
          "nl iterate(2.5) / iterate(-1) / iterate(abc): r(198) (nl.ado)");
    auto two = fit(kExp + ", iterate(2)");
    check(two->rc == "430" && two->S("ic") == 2 && two->S("converged") == 0 && two->M("params") == "b0 b1",
          "nl iterate(2): r(430) after e(ic) 2, e(converged) 0, e(params) are posted (nl.ado). Got " + two->rc);
    auto zero = fit(kExp + ", iterate(0)");
    check(zero->rc == "0" && zero->S("ic") == 0 && zero->S("converged") == 0 && zero->X("b", 0, 0) == 40,
          "nl iterate(0): rc 0, e(ic) 0, e(converged) 0, e(b) the start (nl.ado)");
    check(fit(kExp + ", iterate(1e1)")->S("ic") == 3, "nl iterate(1e1): ten iterations allowed, converges at 3");
  }
  {  // the optimizer's options as nl.ado checks them (no bank cell)
    check(fit(kExp + ", tolerance(abc)")->rc == "7" && fit(kExp + ", tolerance(2)")->rc == "198" &&
              fit(kExp + ", ltolerance(-1)")->rc == "198" && fit(kExp + ", nrtolerance(1.5)")->rc == "198" &&
              fit(kExp + ", epsilon(0)")->rc == "198" && fit(kExp + ", delta(2)")->rc == "198",
          "nl tolerance(abc) r(7); tolerance(2), ltolerance(-1), nrtolerance(1.5), epsilon(0), delta(2) r(198)");
    check(fit(kExp + ", tolerance(1e-6) eps(1e-6)")->rc == "184" &&
              fit(kExp + ", epsilon(1e-5) delta(1e-5)")->rc == "184" &&
              fit(kExp + ", nrtolerance(1e-5) nonrtolerance")->rc == "184",
          "nl tolerance()+eps(), epsilon()+delta(), nrtolerance()+nonrtolerance: r(184)");
    auto e = fit(kExp + ", epsilon(1e-4)");
    auto d = fit(kExp + ", delta(1e-4)");
    check(e->rc == "0" && e->S("epsilon") == 1e-4 && d->S("epsilon") == 1e-4 && e->X("V", 0, 0) == d->X("V", 0, 0) &&
              e->X("V", 0, 0) != fit(kExp)->X("V", 0, 0),
          "nl epsilon(1e-4) / delta(1e-4): e(epsilon) 1e-4 and the covariance on that step");
    auto n = fit(kExp + ", nrtolerance(1e-30)");
    check(n->rc == "430" && n->S("ic") == 300,
          "nl nrtolerance(1e-30): the gradient test never passes, 300 iterations, r(430)");
    check(fit(kExp + ", nonrtolerance")->S("ic") == 3, "nl nonrtolerance: converges at 3 on ptol / vtol alone");
  }
  {  // lnlsq() is an expression; initial() overrides the {name=value} values
    auto a = fit(kExp + ", lnlsq(2)");
    auto b = fit(kExp + ", lnlsq(1+1)");
    check(b->rc == "0" && b->S("lnlsq") == 2 && a->X("b", 0, 0) == b->X("b", 0, 0),
          "nl lnlsq(1+1) is lnlsq(2) (nl.ado evaluates the argument)");
    check(fit(kExp + ", lnlsq(abc)")->rc == "111" && fit(kExp + ", lnlsq(50)")->rc == "482",
          "nl lnlsq(abc): `abc not found` r(111); lnlsq(50): y - 50 <= 0, r(482)");
    auto i = fit(kExp + ", initial(b0 30 b1 -0.0001)");
    check(i->rc == "0" && i->X("init", 0, 0) == 30 && i->X("init", 0, 1) == -0.0001,
          "nl initial(b0 30 b1 -0.0001): e(init) 30 -.0001");
    check(fit(kExp + ", initial(b0 30 b1)")->rc == "480" && fit(kExp + ", initial(zz 30)")->rc == "480" &&
              fit(kExp + ", initial(NOMAT)")->rc == "480",
          "nl initial(): an odd list, an unknown parameter, a missing matrix r(480) (nl.ado)");
    auto s = fit("nl (mpg = {b0=.0123456789}*exp({b1=-0.0003}*weight))");
    check(s->X("init", 0, 0) == 0.0123457,
          "nl {b0=.0123456789}: the start is its %9.0g text .0123457 (8 characters for a positive number)");
  }
  {  // review findings 4-7: the engine's codes, no internal text, string clusters, vce() combinations
    check(fit(kExp + ", hasconstant(zz)")->rc == "498",
          "nl hasconstant(zz): `zz not found among parameters` r(498) (nl.ado)");
    check(fit(kExp + " in 1/2")->rc == "2001", "nl in 1/2 (N = k): a named refusal, r(2001)");
    auto c = fit(kExp + ", vce(cluster make)");
    check(c->rc == "0" && c->S("N_clust") == 74 && c->M("clustvar") == "make",
          "nl vce(cluster make): a string cluster variable, 74 clusters");
    check(fit(kExp + ", vce(gnr) robust")->rc == "198" && fit(kExp + ", vce(hc3) robust")->rc == "198" &&
              fit(kExp + " [pw=trunk], vce(hc3)")->rc == "198" &&
              fit(kExp + ", vce(cluster rep78) cluster(foreign)")->rc == "100",
          "nl vce(gnr)/vce(hc3) with robust r(198); [pw=] vce(hc3) r(198); cluster() naming another "
          "variable than vce(cluster) r(100) (Stata's vce parser)");
    check(fit(kExp + ", vce(cluster rep78) cluster(rep78)")->rc == "0",
          "nl vce(cluster rep78) cluster(rep78): the same variable is accepted");
    check(fit("nl (mpg = {b0=40}*exp({b1=-0.0003}*make))")->rc == "109",
          "nl with a string variable in the expression: type mismatch r(109)");
  }
  {  // r(table) after nl (ec8cce64 / 9efb6fe8 ...): b se t pvalue ll ul df crit eform, 9 x k
    auto f = fit(kExp);
    const piet::eval::EvalMatrix* t = f->s.eval.findClassMatrix('r', "table");
    check(t != nullptr && t->data.size() == 9 && t->data[0].size() == 2 && t->rownames.size() == 9 &&
              t->rownames[0] == "b" && t->rownames[3] == "pvalue" && t->rownames[8] == "eform" &&
              t->colnames[0] == "/b0" && t->data[6][0] == 72,
          "nl r(table): 9 x 2, rows b ... eform, columns /b0 /b1, df e(df_r) 72");
    check(t != nullptr && near(t->data[0][0], 50.39461120929523, 1e-9),
          "nl r(table)[1,1] is e(b)[1,1]: PIET's minimum (R2), not Stata's 50.394534624022796");
  }
  {  // 287ec3c809f36f46 vce(bootstrap, reps(20)): the bootstrap prefix on nl
    auto g =std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", g->s);
    (void)piet::dispatch("set seed 20261110", g->s);
    std::string rc = "0";
    for (const auto& b : piet::dispatch(kExp + ", vce(bootstrap, reps(20))", g->s))
      if (b.is_object() && b.value("type", std::string()) == "error") rc = piet::eval::coarseRc(b);
    check(rc == "0" && g->M("cmd") == "nl" && g->M("prefix") == "bootstrap" && g->M("vce") == "bootstrap" &&
              g->M("vcetype") == "Bootstrap" && g->S("N_reps") == 20 && g->S("k_eq") == 2 &&
              g->M("exp1") == "[/]_b[b0]" && g->M("command") == kExp,
          "nl vce(bootstrap, reps(20)) (287ec3c8): e(cmd) nl, e(prefix) bootstrap, e(N_reps) 20, e(k_eq) 2, "
          "e(exp1) [/]_b[b0], e(command) the line without vce(). Got rc " + rc);
    check(near(g->X("V", 0, 0), 23.144154822161706, 1e-4),
          "nl vce(bootstrap) (287ec3c8): e(V)[1,1] from Stata's replicate draws, within the R2 gap");
    check(fit(kExp + " [aw=trunk], vce(bootstrap, reps(5))")->rc == "101" &&
              fit("bysort foreign: " + kExp + ", vce(bs, reps(5))")->rc == "190" &&
              fit(kExp + ", vce(jackknife)")->rc == "198",
          "nl vce(bootstrap) with weights r(101), under by r(190); vce(jackknife) refused by name");
  }
  // ---- round 3: the second review's findings ------------------------------------
  {  // 1. robust beside any vce() is the resampling-vce parser's r(198) (nl.ado: it
     // runs before nl's own vce parser; no bank cell)
    for (const char* o : {", vce(robust) robust", ", vce(cluster rep78) robust", ", vce(gnr) robust",
                          ", vce(bootstrap, reps(3)) robust"})
      check(fit(kExp + o)->rc == "198", std::string("nl") + o + ": options vce() and robust may not be combined, r(198)");
    check(fit("bysort foreign: " + kExp + ", vce(bs, reps(3)) robust")->rc == "198",
          "nl under by: with vce(bs) and robust: the robust refusal comes before by's r(190)");
  }
  {  // 2. Stata's shortest spellings, from nl.ado's syntax stems: shorter is r(198)
    for (const char* o : {"to(1)", "lt(1)", "lto(1)", "nr(1e-30)", "nrt(1e-30)", "non", "nonr", "it(1)", "ite(1)",
                          "epsi(1e-4)", "epsil(1e-4)", "epsilo(1e-4)", "nol", "nodo"})
      check(fit(kExp + ", " + o)->rc == "198", std::string("nl ..., ") + o + ": option not allowed, r(198)");
    for (const char* o : {"tol(1e-6)", "ltol(1e-7)", "nrtol(1e-5)", "nonrtol", "iter(50)", "epsilon(1e-4)", "nolo",
                          "h(b0)", "l(90)", "r", "va(weight)", "cl(rep78)", "noc", "ln(0)", "in(b0 30)"})
      check(fit(kExp + ", " + o)->rc == "0", std::string("nl ..., ") + o + ": Stata's spelling is accepted");
    auto h = fit(kExp + ", h(b0)");
    check(h->S("cons_j") == 1, "nl ..., h(b0): hasconstant(b0), e(cons_j) 1");
  }
  {  // 3. e(V_modelbased) = A^- (RSS - g A^- g')/RSS: at a start that is not the
     // minimum it is the gnr e(V) times (N - k)/RSS (nl.ado: the optimizer's
     // variance over e(rss)/e(df_r))
    auto r0 = fit(kExp + ", vce(robust) iterate(0)");
    auto g0 = fit(kExp + ", iterate(0)");
    const double scale = 72.0 / r0->S("rss");
    check(r0->rc == "0" && near(r0->X("V_modelbased", 0, 0), g0->X("V", 0, 0) * scale, 1e-12) &&
              near(r0->X("V_modelbased", 1, 1), g0->X("V", 1, 1) * scale, 1e-12),
          "nl vce(robust) iterate(0): e(V_modelbased) carries (RSS - g A^- g')/RSS");
  }
  {  // 4. the optimizer's options are checked before vce() is parsed
    check(fit(kExp + ", vce(foo) tolerance(abc)")->rc == "7", "nl vce(foo) tolerance(abc): r(7) before vce()");
  }
  {  // 5. a missing initial value: the optimizer's infeasible start, without an engine tag
    auto f = std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", f->s);
    std::string rc = "0", msg;
    for (const auto& b : piet::dispatch("nl (mpg = {b0=.}*exp({b1=-0.0003}*weight))", f->s))
      if (b.is_object() && b.value("type", std::string()) == "error") {
        rc = piet::eval::coarseRc(b);
        msg = b.value("message", std::string());
      }
    check(rc == "1400" && msg == "initial values not feasible",
          "nl {b0=.}: initial values not feasible, r(1400), no engine tag. Got " + rc + " " + msg);
  }
  {  // 6. the polish reaches the least-squares minimum on badly conditioned models.
     // Literals for e(b): PIET-independent solutions by Gauss-Newton in 60-digit
     // decimal arithmetic on the analytic derivative (lane scratch r3/ref.py),
     // NOT Stata's values (Stata stops earlier by its rule; no bank cell runs
     // these models). e(ic) 31: PIET's own count under Stata's rule (stage 1,
     // unchanged by the polish), not a Stata record. The base model's literal
     // is round 1's analytic-derivative minimum (PIET's value, rulings R2 / R8).
    auto g = fit("nl (price = {b0=1000}*exp({b1=0.01}*mpg) + {b2=1}*weight)");
    check(g->rc == "0" && g->S("converged") == 1 && g->S("ic") == 31 && near(g->X("b", 0, 0), 873528.16941713123, 1e-13) &&
              near(g->X("b", 0, 1), -0.4334603825100603, 1e-13) && near(g->X("b", 0, 2), 1.8391494413822678, 1e-13),
          "nl price = b0 exp(b1 mpg) + b2 weight: e(b) the least-squares minimum to 1e-13 (round 2 stopped 3.9e-6 short)");
    auto p = fit("nl (price = {b0=1}*weight^{b1=1})");
    check(p->rc == "0" && near(p->X("b", 0, 0), 0.8645709277149809, 1e-13) && near(p->X("b", 0, 1), 1.1059948327860709, 1e-13),
          "nl price = b0 weight^b1: e(b) the least-squares minimum to 1e-13");
    auto m = fit("nl (mpg = {b0=10} + {b1=60}*exp({b2=-0.0005}*weight))");
    check(m->rc == "0" && near(m->X("b", 0, 0), 8.8244617207828693, 1e-13) &&
              near(m->X("b", 0, 2), -0.00050687017297137635, 1e-13),
          "nl mpg = b0 + b1 exp(b2 weight): e(b) the least-squares minimum to 1e-13");
    auto base = fit(kExp);
    check(near(base->X("b", 0, 0), 50.39461120929523, 1e-13),
          "nl base (c8889a7a): e(b)[1,1] the least-squares minimum to 1e-13 (PIET's value, R2/R8)");
  }
  {  // 6b. a parameter that is exactly 0 at the minimum is resolved (the polish
     // measures its step against |b_j| + se_j, not |b_j| alone): y = 5 + e/1000,
     // e the residual of weight on z, so z's least-squares coefficient is 0. A
     // linear model: e(b) must be regress's (the reference, computed in the same
     // session) to rounding level, and no "could not be resolved" note. e(ic) 2
     // is PIET's own count under Stata's rule, not a Stata record (no bank cell).
     // The unresolved path is reachable from a command (review3's unres2.do did
     // until round 4); its choice rule is pinned in tests/unit/test_nlgmm.cpp.
    auto f = std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", f->s);
    for (const char* line : {"gen double z = _n", "quietly regress weight z", "predict double e, resid",
                             "gen double y = 5 + e/1000", "quietly regress y z"})
      (void)piet::dispatch(line, f->s);
    const double regZ = piet::evalScalarExpr("_b[z]", f->s).value_or(std::nan(""));
    const double regCons = piet::evalScalarExpr("_b[_cons]", f->s).value_or(std::nan(""));
    const double seZ = piet::evalScalarExpr("_se[z]", f->s).value_or(std::nan(""));
    std::string rc = "0";
    for (const auto& b : piet::dispatch("nl (y = {b0=4} + {b1=0.1}*z)", f->s))
      if (b.is_object() && b.value("type", std::string()) == "error") rc = piet::eval::coarseRc(b);
    bool noted = false;
    if (f->s.lastEstBlock.has_value() && f->s.lastEstBlock->contains("warnings"))
      for (const auto& w : (*f->s.lastEstBlock)["warnings"])
        if (w.is_string() && w.get<std::string>().find("could not be resolved") != std::string::npos) noted = true;
    check(rc == "0" && f->S("converged") == 1 && f->S("ic") == 2 && !noted,
          "nl with a zero coefficient: rc 0, e(converged) 1, e(ic) 2 (PIET's count under Stata's rule), no note");
    check(std::fabs(f->X("b", 0, 0) - regCons) <= 1e-13 * std::fabs(regCons) &&
              std::fabs(f->X("b", 0, 1) - regZ) <= 1e-11 * seZ,
          "nl with a zero coefficient: e(b) is regress's to 1e-13 (b0) and 1e-11 standard errors (b1)");
  }
  // A fit's "could not be resolved" note, if any, on the session's last estimation.
  auto notedOf = [](piet::SessionState& s) {
    if (s.lastEstBlock.has_value() && s.lastEstBlock->contains("warnings"))
      for (const auto& w : (*s.lastEstBlock)["warnings"])
        if (w.is_string() && w.get<std::string>().find("could not be resolved") != std::string::npos) return true;
    return false;
  };
  auto session = [&](const std::vector<std::string>& lines) {
    auto f = std::make_unique<Fit>(workdir);
    (void)piet::dispatch("use \"" + autoDta + "\", clear", f->s);
    for (const auto& l : lines)
      for (const auto& b : piet::dispatch(l, f->s))
        if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    return f;
  };
  {  // 6c. review3 finding 1: a rate on a very large regressor (t = weight x 1e6, as
     // clock time in ms). The fit must be the well-scaled model's own (g scaled by
     // 1e-6) and reach its 60-digit least-squares minimum (the arm 6 literals of
     // mpg = b0 + b1 exp(b2 weight), lane scratch r3/ref.py); round 3's step
     // overflowed exp() there and posted Stata's stopping point as resolved.
    auto f = session({"gen double t = weight*1e6", "nl (mpg = {c=10} + {a=40}*exp({g=-3e-10}*t))"});
    check(f->rc == "0" && !notedOf(f->s) && near(f->X("b", 0, 0), 8.8244617207828693, 1e-13) &&
              near(f->X("b", 0, 1), 53.505909355402686, 1e-13) && near(f->X("b", 0, 2), -0.00050687017297137635e-6, 1e-13),
          "nl with x up to 5e9: e(b) the least-squares minimum to 1e-13 (g = -5.0687e-10), no note");
  }
  {  // 6d. review3 finding 3: a high-R^2 fit (y ~ 3e6, residuals ~ 50: the residual
     // SS's evaluation noise exceeds the last steps' true gain). It must end
     // resolved, without the note, at the minimum. y is made from auto as
     // review3's C3_resc is made from its own data (x in [.35, .97], k = -2).
     // Literals: the 60-digit Gauss-Newton solution on the data PIET generates
     // (lane scratch r5/armsdata.do -> r5/ref5.py), not Stata's; 1e-11 is the
     // conditioning level (cond ~ 110; PIET 1.25e-12 off, as review3's C3_resc 1.0e-12).
    auto f = session({"gen double x5 = weight/5000", "gen double yy = 900 + 400*x5 + 3e6*exp(-2*x5) + (price-6165)/50",
                      "nl (yy = {c=900} + {s=400}*x5 + {a=3e6}*exp({k=-2}*x5))"});
    check(f->rc == "0" && f->S("converged") == 1 && !notedOf(f->s),
          "nl high-R^2 (y ~ 3e6, residuals ~ 50): rc 0, converged, no 'could not be resolved' note");
    check(near(f->X("b", 0, 0), -4739.2051202940838, 1e-11) && near(f->X("b", 0, 1), 4198.9065615448962, 1e-11) &&
              near(f->X("b", 0, 2), 3005130.6525290557, 1e-11) && near(f->X("b", 0, 3), -1.9966918401991041, 1e-11),
          "nl high-R^2: e(b) the 60-digit least-squares minimum to 1e-11");
  }
  {  // 6g. review4 finding 2: a zero base with a parameter in the exponent (y = a
     // x^b, 5 rows of x = 0): its derivative in b is 0 there, not NaN. Resolved,
     // no note, at the minimum. Literals: the 60-digit Gauss-Newton solution on the
     // data PIET generates (lane scratch r5/armsdata.do -> r5/ref5.py), not Stata's.
    auto f = session({"gen double xz = cond(_n<=5, 0, weight/1000)", "gen double yz = 2*xz^1.3 + (price-6165)/20000",
                      "nl (yz = {a=1}*xz^{b=1.2})"});
    check(f->rc == "0" && f->S("converged") == 1 && !notedOf(f->s) &&
              near(f->X("b", 0, 0), 1.9065715356033828, 1e-13) && near(f->X("b", 0, 1), 1.3416638259324885, 1e-13),
          "nl y = a x^b with x = 0 rows: no note, e(b) the 60-digit least-squares minimum to 1e-13");
  }
  {  // 6f. review4 finding 1: a large-residual fit on which Gauss-Newton contracts
     // only by 1 - mu per step (review4 flat.py's construction: y = exp(x) + c q,
     // x = 0, 1/49, ..., 1, q = x^2 e^x less its projection on e^x and x e^x, c
     // 14.089452795957854 = flat.py's value for mu = .001). The Gauss-Newton
     // polish is still contracting slowly when it stops (est = s / (1 - rho) ~
     // 7e-5); round 7 (rule F) its Hessian certificate fails, the Newton phase
     // reaches the minimum and certifies it: no note, rc 0, e(converged) 1, e(b)
     // the 60-digit least-squares minimum on the data PIET builds (lane scratch
     // review4/r7_armsdata.do -> r7/armsref.py: a 1.00000000000612, b
     // 0.99999999999076994; PIET ~3e-14 off), pinned to 1e-12.
    auto f = std::make_unique<Fit>(workdir);
    for (const char* l : {"clear", "set obs 50", "gen double x = (_n-1)/49", "gen double ex = exp(x)",
                          "gen double f2 = x*ex", "gen double q0 = x^2*ex", "quietly regress q0 ex f2, noconstant",
                          "predict double q, resid", "gen double y = ex + 14.089452795957854*q",
                          "nl (y = {a=1.001}*exp({b=0.999}*x))"})
      for (const auto& b : piet::dispatch(l, f->s))
        if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    check(f->rc == "0" && f->S("converged") == 1 && !notedOf(f->s) && near(f->X("b", 0, 0), 1.00000000000612, 1e-12) &&
              near(f->X("b", 0, 1), 0.99999999999076994, 1e-12),
          "nl slow Gauss-Newton contraction (mu .001): rc 0, converged, no note, e(b) the 60-digit minimum to 1e-12");
    // 6h. coordinator ruling 2026-12-01, round 6 (B1): float() of a constant is a
    // constant. The same fit times float(1) keeps the exact derivative and is
    // judged as without the factor (on the round-5 build the factor sent it to the
    // finite difference, judged on s alone): round 7, the same minimum, no note.
    for (const auto& b : piet::dispatch("nl (y = {a=1.001}*exp({b=0.999}*x)*float(1))", f->s))
      if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    check(f->rc == "0" && f->S("converged") == 1 && !notedOf(f->s) && near(f->X("b", 0, 0), 1.00000000000612, 1e-12) &&
              near(f->X("b", 0, 1), 0.99999999999076994, 1e-12),
          "nl slow contraction times float(1): rc 0, converged, no note, e(b) the 60-digit minimum to 1e-12");
  }
  {  // 6e. the resolution rule's second arm (coordinator rulings 2026-12-01, round
     // 5): a perfect fit with an intercept of 0 (review3's E2_perf0 shape, y = .25
     // x, x = 1..50). Its scaled step stays at ~0.1 (se = 0, a ~ 4e-17: the engine
     // reported s .115 in round 4, lane scratch r4/arms.do through
     // review3/cobra_tap.sh), but its whole residual SS (3e-33) is within the SS's
     // evaluation noise: resolved, no note. Literals: the exact fit (0, .25).
    auto f = std::make_unique<Fit>(workdir);
    for (const char* l : {"clear", "set obs 50", "gen double x = _n", "gen double y = 0.25*x",
                          "nl (y = {a=1} + {s=1}*x)"})
      for (const auto& b : piet::dispatch(l, f->s))
        if (b.is_object() && b.value("type", std::string()) == "error") f->rc = piet::eval::coarseRc(b);
    check(f->rc == "0" && f->S("converged") == 1 && !notedOf(f->s) && std::fabs(f->X("b", 0, 0)) <= 1e-15 &&
              f->X("b", 0, 1) == 0.25,
          "nl perfect fit, intercept 0: resolved without a note, e(b) (0, .25) to rounding");
  }
  fs::remove_all(workdir, ec);
}
