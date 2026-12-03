// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// `mi` (estimation/multiple_imputation.cpp, mi_styles.cpp, mi_estimate.cpp):
// the declaration styles and their system variables, the refusals' return
// codes, mi describe's r(), and mi estimate's combination. Evidence: the
// PIET-vs-Stata truth bank (StataBE 19.5, 2026-11-10), cell ids in each arm.
#include "selftest_feature_cases.h"

#include <cmath>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "estimation/estimator_command_support.h"  // e3::writeColumn
#include "estimation/mi_impute_internal.h"
#include "piet/dispatcher.h"
#include "piet/display_hardening.h"
#include "piet/eval/errors.h"
#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

void testMiMultipleImputation() {
  std::printf("[selftest] --- mi: styles, refusal rcs, describe r(), estimate combination ---\n");
  namespace fs = std::filesystem;
  std::string workdir = (fs::temp_directory_path() / "piet_native_selftest_mi").u8string();
  std::error_code ec;
  fs::remove_all(workdir, ec);
  fs::create_directories(workdir, ec);
  // 20 observations, 4 variables; y missing in 1/3 (3 incomplete observations)
  auto seeded = [&workdir]() {
    auto s = std::make_unique<piet::SessionState>(workdir);
    for (const char* c : {"clear", "set obs 20", "generate double y = 100 + 3*_n + mod(_n*7,5)",
                          "generate double x = 10 + mod(_n*7,13)", "generate double z = 5 + mod(_n*3,7)",
                          "generate byte g = mod(_n,2)", "replace y = . in 1/3"})
      (void)piet::dispatch(c, *s);
    return s;
  };
  auto rcOf = [](const nlohmann::ordered_json& blocks) {
    std::string rc = "0";
    auto one = [&rc](const nlohmann::ordered_json& b) {
      if (b.is_object() && b.value("type", std::string()) == "error") rc = piet::eval::coarseRc(b);
    };
    if (blocks.is_array())
      for (const auto& b : blocks) one(b);
    else
      one(blocks);
    return rc;
  };
  auto runAll = [&rcOf](piet::SessionState& s, std::initializer_list<const char*> lines) {
    std::string rc = "0";
    for (const char* l : lines) {
      try {
        rc = rcOf(piet::dispatch(l, s));
      } catch (const std::exception& e) {
        rc = std::string("EXC ") + e.what();
      }
      if (rc != "0") return std::string(l) + " -> " + rc;
    }
    return rc;
  };
  auto nVars = [](piet::SessionState& s) { return s.datastore() ? s.datastore()->nCols() : -1; };
  auto rScalar = [](piet::SessionState& s, const char* k) {
    const double* v = s.eval.rValues.find(k);
    return v ? *v : std::nan("");
  };

  // mi set adds the style's system variables: wide _mi_miss (+1), mlong/flong
  // _mi_miss _mi_m _mi_id (+3) (bank fd713922 K 13, de831eef K 15, 5cea0971 K 15).
  for (const auto& [style, add] : {std::pair<const char*, int>{"wide", 1}, {"mlong", 3}, {"flong", 3}}) {
    auto s = seeded();
    const int k0 = nVars(*s);
    const std::string rc = runAll(*s, {(std::string("mi set ") + style).c_str()});
    w2check(rc == "0" && nVars(*s) == k0 + add,
            std::string("mi: `mi set ") + style + "` adds " + std::to_string(add) + " system variables. Got " + rc +
                ", K " + std::to_string(nVars(*s) - k0));
  }
  // Refusals (bank a5cdc939 119, 8b697fb7 199, 0910640830 198, 841662b0 198,
  // 6a9165af 199, ee108573 119, 6105496327 100).
  const char* refusals[][2] = {
      {"mi register imputed y", "119"}, {"mi , zzabbrprobe", "199"}, {"mi set zzstyle", "198"},
      {"mi", "198"},                    {"mi zzsubcmd", "199"},      {"mi describe", "119"},
  };
  for (const auto& r : refusals) {
    auto s = seeded();
    const std::string rc = runAll(*s, {r[0]});
    w2check(rc == std::string(r[0]) + " -> " + r[1], std::string("mi: `") + r[0] + "` is r(" + r[1] + "). Got " + rc);
  }
  {
    // mi set, register, update, convert and extract print nothing and leave no block, not an
    // empty display block (bank de831eef `mi set mlong`, 87561c41 `mi register regular price
    // mpg`, e889bfc4 `mi update`, 3ac5bc7d `mi convert mlong, clear`, 983abac5 `mi extract 1,
    // clear`: no output between the command and the next). mi set M to the current M says so
    // (mi_cmd_set.ado's note; no bank cell).
    auto s = seeded();
    auto shown = [&s](const char* line) {
      std::string t;
      int n = 0;
      const nlohmann::ordered_json r = piet::dispatch(line, *s);
      const nlohmann::ordered_json all = r.is_array() ? r : nlohmann::ordered_json::array({r});
      for (const auto& b : all) {
        if (!b.is_object() || b.value("type", std::string()) == "echo") continue;
        ++n;
        if (b.value("type", std::string()) == "display") t += b.value("text", std::string());
      }
      return std::to_string(n) + ":" + t;
    };
    for (const char* line : {"mi set mlong", "mi set mlong", "mi register imputed z", "mi register regular x",
                             "mi update", "mi convert flong, clear", "mi extract 0, clear"}) {
      const std::string got = shown(line);
      w2check(got == "0:", std::string("mi: `") + line + "` leaves no block. Got " + got);
    }
    // mi register imputed of a variable with missing values: wide marks _mi_miss and says
    // nothing (bank 69abf06c, 87561c41); mlong and flong recount it and say how many m=0
    // observations are now incomplete (bank c3038690 mlong). mi unregister in wide recounts
    // and says how many are complete again (mi_cmd_unregister.ado's update; no bank cell).
    for (const char* style : {"wide", "mlong", "flong"}) {
      s = seeded();
      (void)runAll(*s, {(std::string("mi set ") + style).c_str()});
      const std::string got = shown("mi register imputed y");
      const std::string want = std::string(style) == "wide" ? "0:" : "1:(3 m=0 obs now marked as incomplete)";
      w2check(got == want, std::string("mi: `mi register imputed y` in ") + style + " shows `" + want +
                               "`. Got " + got);
      if (std::string(style) == "wide") {
        const std::string un = shown("mi unregister y");
        w2check(un == "1:(3 m=0 obs now marked as complete)",
                "mi: `mi unregister y` in wide says 3 m=0 obs are complete again. Got " + un);
      }
    }
    s = seeded();
    (void)runAll(*s, {"mi set wide", "mi set M = 2"});
    const std::string same = shown("mi set M = 2");
    w2check(same == "1:(number of imputations M = 2 unchanged)",
            "mi: `mi set M = 2` at M = 2 says M is unchanged. Got " + same);
    // A resulting M below 0 or above 1000 is refused r(198) and M stays (mi_cmd_set.ado's
    // rule and message; no bank cell), not clamped to 0.
    for (const auto& [line, m] : {std::pair<const char*, const char*>{"mi set M -= 3", "-1"},
                                  {"mi set M = -1", "-1"}, {"mi set M += 999", "1001"}}) {
      const nlohmann::ordered_json r = piet::dispatch(line, *s);
      const nlohmann::ordered_json all = r.is_array() ? r : nlohmann::ordered_json::array({r});
      std::string msg;
      for (const auto& b : all)
        if (b.is_object() && b.value("type", std::string()) == "error") msg = b.value("message", std::string());
      const std::string rc = rcOf(r);
      (void)runAll(*s, {"mi query"});
      const std::string want = std::string(line) + " results in M = " + m +
                               "\n    M must be between 0 and 1000, inclusive";
      w2check(rc == "198" && msg == want && rScalar(*s, "M") == 2,
              std::string("mi: `") + line + "` at M = 2 is r(198) `" + want + "`, M stays 2. Got r(" + rc +
                  ") `" + msg + "`");
    }
  }
  {
    auto s = seeded();
    const std::string rc = runAll(*s, {"mi set wide", "mi reset"});
    w2check(rc == "mi reset -> 100", "mi: `mi reset` without a varlist is r(100) (bank 61054963). Got " + rc);
  }
  {
    // extract without clear after a change: r(4) (bank c3038690)
    auto s = seeded();
    const std::string rc = runAll(*s, {"mi set mlong", "mi register imputed y",
                                       "mi impute regress y = x z, add(2) rseed(1)", "mi extract 1"});
    w2check(rc == "mi extract 1 -> 4", "mi: `mi extract 1` on changed data without clear is r(4) (bank c3038690). Got " + rc);
  }
  {
    // describe after set wide + register: r(N) r(N_complete) r(N_incomplete) r(M)
    // and r(_0_miss_ivars) (bank 69abf06c: 74 / 69 / 5 / 0 / "5")
    auto s = seeded();
    const std::string rc = runAll(*s, {"mi set wide", "mi register imputed y", "mi describe"});
    const std::string* miss = s->eval.rStrings.find("_0_miss_ivars");
    w2check(rc == "0" && rScalar(*s, "N") == 20 && rScalar(*s, "N_complete") == 17 &&
                rScalar(*s, "N_incomplete") == 3 && rScalar(*s, "M") == 0 && miss != nullptr && *miss == "3",
            "mi: `mi describe` r(N) 20, r(N_complete) 17, r(N_incomplete) 3, r(M) 0, r(_0_miss_ivars) \"3\". Got " + rc);
  }
  {
    // mi impute regress posts the accounting matrices; mlong keeps M copies of
    // the incomplete observations only (bank 0b7660f3 r(N) 74 r(N_imputed) 6 r(_N_e) 68;
    // 3ac5bc7d mlong N 86 = 74 + 2*6).
    auto s = seeded();
    const std::string rc = runAll(*s, {"mi set mlong", "mi register imputed y",
                                       "mi impute regress y = x z, add(2) rseed(1)"});
    const auto* nimp = s->eval.findClassMatrix('r', "N_imputed");
    const auto* ne = s->eval.findClassMatrix('r', "_N_e");
    w2check(rc == "0" && rScalar(*s, "M") == 2 && nimp != nullptr && nimp->data[0][0] == 3 && ne != nullptr &&
                ne->data[0][0] == 17 && s->datastore()->nRows() == 26,
            "mi: `mi impute regress` r(M) 2, r(N_imputed) 3, r(_N_e) 17, mlong rows 20 + 2*3. Got " + rc);
    // converting keeps the imputations: flong is every observation per m (dc3870b0 N 222 = 3*74)
    const std::string rc2 = runAll(*s, {"mi convert flong, clear"});
    w2check(rc2 == "0" && s->datastore()->nRows() == 60, "mi: `mi convert flong` holds 3 x 20 rows. Got " + rc2);
    const std::string rc3 = runAll(*s, {"mi convert wide, clear"});
    w2check(rc3 == "0" && s->datastore()->nRows() == 20 && s->datastore()->has("_1_y") &&
                s->datastore()->has("_2_y"),
            "mi: `mi convert wide` holds 20 rows and _1_y _2_y. Got " + rc3);
  }
  {
    // mi estimate: e(b_mi) is the mean of the per-imputation estimates (Rubin),
    // e(M_mi) the imputations used, and the equal-FMI model test's gamma uses
    // tr(B T^-1) (bank dc9e76ea e(df_r_mi) 76.77345006953051, verified on
    // Stata's own imputed data).
    auto s = seeded();
    std::string rc = runAll(*s, {"mi set wide", "mi register imputed y",
                                 "mi impute regress y = x z, add(3) rseed(7)", "mi estimate: regress y x z"});
    const auto* bmiPtr = s->eval.findClassMatrix('e', "b_mi");
    const double bmi11 = bmiPtr != nullptr ? bmiPtr->data[0][0] : std::nan("");  // copied: the fits below replace e()
    // per-imputation slopes from the wide variables themselves
    double slopes = 0;
    for (int m = 1; m <= 3; ++m) {
      const std::string fit = "quietly regress _" + std::to_string(m) + "_y x z";
      (void)piet::dispatch(fit, *s);
      const auto b = s->eval.resolveEMatrix("b");
      if (b) slopes += b->data[0][0] / 3.0;
    }
    const double mean = slopes;
    w2check(rc == "0" && std::fabs(bmi11 - mean) <= 1e-9 * std::fabs(mean),
            "mi: `mi estimate` e(b_mi)[1,1] is the mean of the 3 imputations' slopes. Got " + rc);
  }
  // Rubin's rules on Stata's own imputations: vs-stata bank cell dc9e76ea
  // (`mi estimate: regress price mpg weight` on art/dc9e76eac9344bc6.after.dta,
  // the auto data with price missing in 1/6 and StataBE 19.5's three imputed
  // prices). The data below are that file's price, mpg, weight, _1_price,
  // _2_price, _3_price; every expected value is the bank's e() (closed form: 1e-9).
  {
    const std::string csv = workdir + "/mi_bank_dc9e76ea.csv";
    {
      std::ofstream f(csv);
      f << "price,mpg,weight,p1,p2,p3\n"
      ",22,2930,7404.6513671875,6853.599609375,7373.04248046875\n"
      ",17,3350,9859.517578125,6499.27294921875,4903.55322265625\n"
      ",22,2640,5811.88720703125,3181.676513671875,10743.7119140625\n"
      ",20,3250,7426.24072265625,2773.47412109375,5949.19580078125\n"
      ",15,4080,15422.3447265625,9431.259765625,7266.93603515625\n"
      ",18,3670,10066.517578125,9967.9052734375,9898.4736328125\n4453,26,2230,,,\n5189,20,3280,,,\n"
      "10372,16,3880,,,\n4082,19,3400,,,\n11385,14,4330,,,\n14500,14,3900,,,\n15906,21,4290,,,\n"
      "3299,29,2110,,,\n5705,16,3690,,,\n4504,22,3180,,,\n5104,22,3220,,,\n3667,24,2750,,,\n"
      "3955,19,3430,,,\n3984,30,2120,,,\n4010,18,3600,,,\n5886,16,3600,,,\n6342,17,3740,,,\n"
      "4389,28,1800,,,\n4187,21,2650,,,\n11497,12,4840,,,\n13594,12,4720,,,\n13466,14,3830,,,\n"
      "3829,22,2580,,,\n5379,14,4060,,,\n6165,15,3720,,,\n4516,18,3370,,,\n6303,14,4130,,,\n"
      "3291,20,2830,,,\n8814,21,4060,,,\n5172,19,3310,,,\n4733,19,3300,,,\n4890,18,3690,,,\n"
      "4181,19,3370,,,\n4195,24,2730,,,\n10371,16,4030,,,\n4647,28,3260,,,\n4425,34,1800,,,\n"
      "4482,25,2200,,,\n6486,26,2520,,,\n4060,18,3330,,,\n5798,18,3700,,,\n4934,18,3470,,,\n"
      "5222,19,3210,,,\n4723,19,3200,,,\n4424,19,3420,,,\n4172,24,2690,,,\n9690,17,2830,,,\n"
      "6295,23,2070,,,\n9735,25,2650,,,\n6229,23,2370,,,\n4589,35,2020,,,\n5079,24,2280,,,\n"
      "8129,21,2750,,,\n4296,21,2130,,,\n5799,25,2240,,,\n4499,28,1760,,,\n3995,30,1980,,,\n"
      "12990,14,3420,,,\n3895,26,1830,,,\n3798,35,2050,,,\n5899,18,2410,,,\n3748,31,2200,,,\n"
      "5719,18,2670,,,\n7140,23,2160,,,\n5397,41,2040,,,\n4697,25,1930,,,\n6850,25,1990,,,\n"
      "11995,17,3170,,,\n";
    }
    auto bankData = [&]() {
      auto s = std::make_unique<piet::SessionState>(workdir);
      const std::string imp = "import delimited using \"" + csv + "\", clear";
      for (const std::string c : {imp, std::string("recast double price"), std::string("mi set wide"),
                                  std::string("mi register imputed price"), std::string("mi set M = 3"),
                                  std::string("replace _1_price = p1 if price >= ."),
                                  std::string("replace _2_price = p2 if price >= ."),
                                  std::string("replace _3_price = p3 if price >= ."), std::string("drop p1 p2 p3")})
        (void)piet::dispatch(c, *s);
      return s;
    };
    auto eS = [](piet::SessionState& s, const char* k) {
      return piet::evalScalarExpr(std::string("e(") + k + ")", s).value_or(std::nan(""));
    };
    auto nearRel = [](double got, double want) { return std::fabs(got - want) <= 1e-9 * std::fabs(want); };
    auto s = bankData();
    std::string rc = runAll(*s, {"mi estimate: regress price mpg weight"});
    const struct {
      const char* name;
      double want;
    } pins[] = {{"df_r_mi", 76.77345006953051},     {"F_mi", 14.389575294140702},
                {"p_mi", 4.928704175659578e-06},    {"df_min_mi", 59.89984614252464},
                {"df_avg_mi", 65.17583287795541},   {"df_max_mi", 68.43221307394074},
                {"rvi_avg_mi", 0.13147200412682736}, {"rvi_avg_F_mi", 0.0953192843582214},
                {"fmi_max_mi", 0.05770175908073494}, {"df_c_mi", 71.0},
                {"df_m_mi", 2.0},                   {"k_eq_model_mi", 1.0},
                {"N_mi", 74.0},                     {"esampvary_mi", 0.0}};
    for (const auto& p : pins)
      w2check(rc == "0" && nearRel(eS(*s, p.name), p.want),
              std::string("mi estimate (bank dc9e76ea): e(") + p.name + ") is Stata's " + std::to_string(p.want) +
                  ". Got rc " + rc + ", " + std::to_string(eS(*s, p.name)));
    // the equal-FMI model test reread by mi test (bank 0879c8f7: r(F) 14.3895752941407, r(df_r) 76.77345006953051)
    rc = runAll(*s, {"mi test mpg weight"});
    w2check(rc == "0" && nearRel(rScalar(*s, "F"), 14.3895752941407) && nearRel(rScalar(*s, "df_r"), 76.77345006953051),
            "mi test mpg weight (bank 0879c8f7): r(F) 14.3895752941407, r(df_r) 76.77345006953051. Got " + rc);
    // ufmitest: F = q'T^-1 q/k = 13.314483111340... on these data (an independent numpy
    // computation of [MI] mi estimate formula (5)); its small-sample df takes the
    // Barnard-Rubin form the equal-FMI test's k(M-1) <= 4 branch is verified with
    // above (51.1823000463...). No bank cell carries ufmitest.
    rc = runAll(*s, {"mi estimate, ufmitest: regress price mpg weight"});
    w2check(rc == "0" && nearRel(eS(*s, "F_mi"), 13.31448311134088) && nearRel(eS(*s, "df_r_mi"), 51.18230004635381) &&
                eS(*s, "ufmi_mi") == 1,
            "mi estimate, ufmitest: e(F_mi) 13.31448311134088, e(df_r_mi) 51.18230004635381. Got " + rc);
    rc = runAll(*s, {"mi estimate, nosmall ufmitest: regress price mpg weight"});
    w2check(rc == "0" && nearRel(eS(*s, "df_r_mi"), 264.0887600613857),
            "mi estimate, nosmall ufmitest: e(df_r_mi) = (M-1)(1+1/r_ave)^2 = 264.0887600613857. Got " + rc);
    // estimates identical in every imputation: no between variance, df missing (help mi_missingdf)
    rc = runAll(*s, {"mi estimate: regress mpg weight"});
    const auto* df = s->eval.findClassMatrix('e', "df_mi");
    const auto* bb = s->eval.findClassMatrix('e', "B_mi");
    w2check(rc == "0" && df != nullptr && std::isnan(df->data[0][0]) && std::isnan(df->data[0][1]) &&
                bb != nullptr && bb->data[0][0] == 0.0 && eS(*s, "_dfnote_mi") == 1,
            "mi estimate on complete variables: e(B_mi) exactly 0, e(df_mi) missing, e(_dfnote_mi) 1. Got " + rc);
    // the estimation sample varies (price > 5000 differs across m): r(459) unless esampvaryok
    rc = runAll(*s, {"mi estimate: regress mpg weight if price > 5000"});
    w2check(rc == "mi estimate: regress mpg weight if price > 5000 -> 459",
            "mi estimate: an estimation sample varying across m is r(459). Got " + rc);
    rc = runAll(*s, {"mi estimate, esampvaryok: regress mpg weight if price > 5000"});
    w2check(rc == "0" && eS(*s, "esampvary_mi") == 1 && eS(*s, "N_min_mi") < eS(*s, "N_max_mi"),
            "mi estimate, esampvaryok: e(esampvary_mi) 1, N_min < N_max. Got " + rc);
    // option checks (Stata's common-options rules): r(198) / numlists
    const char* bad[][2] = {{"mi estimate, noisily dots: regress price mpg weight", "198"},
                            {"mi estimate, level(200): regress price mpg weight", "198"},
                            {"mi estimate, level(abc): regress price mpg weight", "198"},
                            {"mi estimate, imputations(1 1 2): regress price mpg weight", "198"},
                            {"mi estimate, imputations(1 4): regress price mpg weight", "125"},
                            {"mi test mpg = weight", "101"}};
    for (const auto& b : bad) {
      rc = runAll(*s, {b[0]});
      w2check(rc == std::string(b[0]) + " -> " + b[1], std::string("mi: `") + b[0] + "` is r(" + b[1] + "). Got " + rc);
    }
    rc = runAll(*s, {"mi estimate, imputations(1(1)3): regress price mpg weight"});
    const std::string* mlist = s->eval.eStrings.find("m_mi");
    w2check(rc == "0" && mlist != nullptr && *mlist == "1 2 3", "mi estimate, imputations(1(1)3): e(m_mi) \"1 2 3\". Got " + rc);
  }
  // mi xeq / mi passive / mi describe, detail ([MI] mi xeq, mi passive, mi describe;
  // no bank cell runs these forms). The seeded y is missing in 1/3; the imputed
  // values are set by hand: 10*m in observations 1..3.
  {
    auto imputed = [&](const char* style) {
      auto s = seeded();
      (void)runAll(*s, {(std::string("mi set ") + style).c_str(), "mi register imputed y", "mi set M = 2"});
      if (std::string(style) == "wide")
        (void)runAll(*s, {"replace _1_y = 10 in 1/3", "replace _2_y = 20 in 1/3"});
      else
        (void)runAll(*s, {"replace y = 10*_mi_m if _mi_m > 0"});
      return s;
    };
    // a data change made under mi xeq is kept, in each m (mlong)
    auto s = imputed("mlong");
    std::string rc = runAll(*s, {"generate double ly = .", "mi register passive ly", "mi xeq: replace ly = ln(y)",
                                 "summarize ly if _mi_m == 2"});
    w2check(rc == "0" && std::fabs(rScalar(*s, "max") - std::log(20.0)) < 1e-12 && rScalar(*s, "N") == 3,
            "mi xeq: replace ly = ln(y) is kept in m=2 (ln 20 in its 3 rows). Got " + rc);
    // commands separated by `;`, a numlist range, and r() as the last command left it
    rc = runAll(*s, {"mi xeq 1/2: summarize y; summarize x"});
    w2check(rc == "0" && rScalar(*s, "N") == 20 && std::fabs(rScalar(*s, "mean") - 15.9) < 1e-12,
            "mi xeq 1/2: a; b runs b last on m=2 and keeps its r(). Got " + rc);
    // an observation dropped in one m is dropped in all
    rc = runAll(*s, {"mi xeq 1: drop if x == 11", "count if _mi_m == 0"});
    w2check(rc == "0" && rScalar(*s, "N") == 18, "mi xeq 1: drop if x == 11 drops those 2 observations in every m. Got " + rc);
    // mi passive: egen runs on each imputation's data (flong: min(y) is the imputed 10*m in m)
    auto f = imputed("flong");
    rc = runAll(*f, {"mi passive: egen mn = min(y)", "summarize mn if _mi_m == 1"});
    w2check(rc == "0" && rScalar(*f, "min") == 10 && rScalar(*f, "max") == 10,
            "mi passive: egen mn = min(y) is 10 in m=1 (flong). Got " + rc);
    rc = runAll(*f, {"mi passive: egen t = rowtotal(y x)", "summarize t if _mi_m == 2 & y == 20"});
    w2check(rc == "0" && rScalar(*f, "N") == 3, "mi passive: egen t = rowtotal(y x) runs. Got " + rc);
    // a failing command leaves nothing behind
    rc = runAll(*f, {"mi passive: generate bad = nosuchvar + 1"});
    w2check(rc != "0" && !f->datastore()->has("bad"), "mi passive: a failing generate leaves no variable. Got " + rc);
    rc = runAll(*f, {"mi passive, noisily: generate q = y*2"});
    w2check(rc == "mi passive, noisily: generate q = y*2 -> 198", "mi passive, noisily is r(198). Got " + rc);
    rc = runAll(*f, {"mi passive, noupdate nopreserve: generate q = y*2"});
    w2check(rc == "0", "mi passive, noupdate nopreserve is accepted. Got " + rc);
    rc = runAll(*f, {"generate id = _n", "mi passive: by g (x): generate cs = sum(y)"});
    w2check(rc == "0" && f->datastore()->has("cs"), "mi passive: by g (x): generate is accepted. Got " + rc);
    // wide: the passive variable's m copies take each m's values
    auto w = imputed("wide");
    rc = runAll(*w, {"mi passive: egen mn = min(y)", "summarize _2_mn in 1"});
    w2check(rc == "0" && rScalar(*w, "max") == 20, "mi passive (wide): _2_mn is min(_2_y) = 20 for an imputed row. Got " + rc);
    // describe, detail: each m's missing counts
    rc = runAll(*w, {"mi describe, detail"});
    const std::string* m1 = w->eval.rStrings.find("_1_miss_ivars");
    w2check(rc == "0" && m1 != nullptr && *m1 == "0", "mi describe, detail: r(_1_miss_ivars) \"0\". Got " + rc);
    // flongsep's mi set M is refused by name, not as a syntax error
    auto fs = seeded();
    rc = runAll(*fs, {"mi set flongsep mifs", "mi set M = 2"});
    w2check(rc != "0" && rc.find("-> 198") == std::string::npos,
            "mi set M on flongsep data is refused as not implemented, not r(198). Got " + rc);
  }
  {
    // misstable nested (utility/misstable.cpp), reached by mi misstable nested.
    // Two variables, neither nested in the other: one statement each, from the
    // smaller count to the larger, r(stmt1wc) only for the first (bank dbd9a7eb /
    // 82086dad: r(stmt1) tenure, r(stmt1wc) tenure(15), r(stmt2) union, r(vars)
    // "union tenure", r(K) 2). A chain: female and age missing together, inside
    // dept ([R] misstable example 4: female(3) <-> age(3) -> dept(9)).
    auto s = std::make_unique<piet::SessionState>(workdir);
    std::string rc = runAll(*s, {"clear", "set obs 125", "generate dept = 1", "generate age = 20",
                                 "generate female = 1", "generate m1 = 1", "generate off = 1",
                                 "replace dept = . in 1/9", "replace age = . in 1/3",
                                 "replace female = . in 1/3", "replace off = . in 60/70",
                                 "misstable nested off dept"});
    auto rStr = [&s](const char* k) {
      const std::string* v = s->eval.rStrings.find(k);
      return v ? *v : std::string("<unset>");
    };
    w2check(rc == "0" && rScalar(*s, "K") == 2 && rStr("stmt1") == "dept" && rStr("stmt1wc") == "dept(9)" &&
                rStr("stmt2") == "off" && rStr("stmt2wc") == "<unset>" && rStr("vars") == "off dept",
            "misstable nested off dept: dept, off; stmt1wc dept(9) (bank dbd9a7eb shape). Got " + rc + " " +
                rStr("stmt1") + " / " + rStr("stmt1wc") + " / " + rStr("stmt2"));
    rc = runAll(*s, {"misstable nested dept age female"});
    w2check(rc == "0" && rScalar(*s, "K") == 1 && rStr("stmt1") == "female <-> age -> dept" &&
                rStr("stmt1wc") == "female(3) <-> age(3) -> dept(9)" && rStr("vars") == "dept age female",
            "misstable nested: female(3) <-> age(3) -> dept(9) ([R] misstable ex. 4). Got " + rc + " " +
                rStr("stmt1wc"));
    rc = runAll(*s, {"misstable nested dept, asis"});
    w2check(rc == "misstable nested dept, asis -> 198", "misstable nested, asis is r(198). Got " + rc);
    rc = runAll(*s, {"misstable nested m1"});
    w2check(rc == "0" && rScalar(*s, "K") == 0 && rStr("vars") == "<unset>",
            "misstable nested on a variable without missing values: r(K) 0. Got " + rc);
  }
  {
    // mi impute's own logit / ordered-logit fits (estimation/mi_impute_methods.cpp)
    // are the maximum-likelihood estimates PIET's logit / ologit commands give
    // (those are pinned to Stata elsewhere): coefficients and variance to 1e-7.
    namespace mii = piet::handlers::mi::impute;
    auto s = std::make_unique<piet::SessionState>(workdir);
    std::string rc = runAll(*s, {"clear", "set obs 60", "generate double x = mod(_n*7, 11) + _n/10",
                                 "generate double z = mod(_n*5, 13)",
                                 "generate byte b = mod(_n*3, 7) + x/4 > 4",
                                 "generate byte o = 1 + (x + mod(_n,5) > 6) + (x + mod(_n,5) > 10)"});
    auto col = [&s](const char* v) {
      const double* p = s->datastore()->col(v).f64();
      return std::vector<double>(p, p + s->datastore()->nRows());
    };
    const auto x = col("x"), z = col("z"), b = col("b"), o = col("o");
    std::vector<long long> all;
    for (long long i = 0; i < 60; ++i) all.push_back(i);
    auto compare = [&](const char* method, const std::vector<double>& y, const char* cmd) {
      mii::UvModel m;
      m.method = method;
      mii::UvFit f;
      int frc = 0;
      std::string msg;
      const bool ok = mii::fitModel(m, y, {&x, &z}, all, &f, &frc, &msg);
      std::string rc2 = runAll(*s, {cmd});
      int why = 0;
      std::string whyS;
      auto eb = s->eval.resolveEMatrix("b", &why, &whyS);
      auto eV = s->eval.resolveEMatrix("V", &why, &whyS);
      double worst = ok && eb && eV ? 0 : 1;
      if (ok && eb && eV && eb->data[0].size() == f.beta.size())
        for (size_t i = 0; i < f.beta.size(); ++i) {
          worst = std::max(worst, std::fabs(f.beta[i] - eb->data[0][i]) / (std::fabs(eb->data[0][i]) + 1e-8));
          for (size_t j = 0; j < f.beta.size(); ++j)
            worst = std::max(worst, std::fabs(f.V[i][j] - eV->data[i][j]) / (std::fabs(eV->data[i][j]) + 1e-8));
        }
      else
        worst = 1;
      w2check(rc2 == "0" && worst < 1e-7,
              std::string("mi impute ") + method + ": the observed-data fit equals `" + cmd +
                  "` (b and V to 1e-7). Worst relative difference " + std::to_string(worst) + " " + msg);
    };
    compare("logit", b, "logit b x z");
    // ologit: PIET's `ologit` stops at Stata's default convergence, about 2e-7
    // short of the maximum here (score 3e-6); mi impute's fit runs to the
    // maximum, so it is pinned to the exact MLE instead (an independent numpy
    // Newton on the analytic score, score < 1e-14: lanes/m15_S12a/r3/ol.py).
    {
      mii::UvModel m;
      m.method = "ologit";
      mii::UvFit f;
      int frc = 0;
      std::string msg;
      const bool ok = mii::fitModel(m, o, {&x, &z}, all, &f, &frc, &msg);
      const double exact[4] = {1.1915727465669133, 0.07363089700331026, 5.068757003938124, 10.10700088993137};
      double worst = ok && f.beta.size() == 4 ? 0 : 1;
      for (size_t i = 0; ok && i < f.beta.size() && i < 4; ++i)
        worst = std::max(worst, std::fabs(f.beta[i] - exact[i]) / std::fabs(exact[i]));
      w2check(worst < 1e-9, "mi impute ologit: the observed-data fit is the exact MLE (1e-9). Worst " +
                                std::to_string(worst) + " " + msg);
    }
    (void)rc;
  }
  {
    // mi impute pmm / logit / chained / mvn on the seeded data (y missing in 1/3):
    // the accounting r() matrices, r(rngstate) = the state after rseed(), and the
    // imputed values' kind (bank beff5dd8 pmm: r(knn) 3, r(N) 74, r(N_imputed) 6,
    // r(_N_e) 68; 53ebbd76 logit r(pp) 0 r(augment) 0; c0153257 chained
    // r(pattern) monotone, r(init) monotone, r(burnin) 0; 344c75e2 mvn).
    auto s = seeded();
    std::string rc = runAll(*s, {"set seed 1"});
    const std::string state1 = s->seed.stream().state_string();
    rc = runAll(*s, {"set seed 20261110", "mi set wide", "mi register imputed y",
                     "mi impute pmm y = x z, add(2) rseed(1) knn(3)"});
    const auto* nimp = s->eval.findClassMatrix('r', "N_imputed");
    const auto* ne = s->eval.findClassMatrix('r', "_N_e");
    const std::string* st = s->eval.rStrings.find("rngstate");
    w2check(rc == "0" && rScalar(*s, "knn") == 3 && nimp != nullptr && nimp->data[0][0] == 3 && ne != nullptr &&
                ne->data[0][0] == 17 && st != nullptr && *st == state1,
            "mi impute pmm: r(knn) 3, r(N_imputed) 3, r(_N_e) 17, r(rngstate) = state after set seed 1. Got " + rc);
    // pmm imputes observed values
    {
      const double* y = s->datastore()->col("y").f64();
      const double* y1 = s->datastore()->col("_1_y").f64();
      int found = 0;
      for (int i = 0; i < 3; ++i)
        for (int j = 3; j < 20; ++j)
          if (y1[i] == y[j]) {
            ++found;
            break;
          }
      w2check(found == 3, "mi impute pmm: every imputed value is an observed one. Found " + std::to_string(found));
    }
    rc = runAll(*s, {"mi impute pmm y = x z, add(1)"});
    w2check(rc == "mi impute pmm y = x z, add(1) -> 198", "mi impute pmm without knn() is r(198). Got " + rc);
    {
      const auto out = piet::dispatch("mi impute pmm y = x z, add(1) knn(2) bootstrap", *s);
      const std::string txt = out.dump();
      w2check(txt.find("`bootstrap` of `mi impute pmm` is not implemented") != std::string::npos,
              "mi impute pmm, bootstrap is refused by name. Got " + txt.substr(0, 200));
    }

    auto l = seeded();
    rc = runAll(*l, {"replace g = . in 1/3", "mi set flong", "mi register imputed g",
                     "mi impute logit g = x z, add(2) rseed(1)", "count if _mi_m > 0 & !inlist(g, 0, 1)"});
    w2check(rc == "0" && rScalar(*l, "N") == 0, "mi impute logit (flong): imputed values are 0 or 1. Got " + rc);
    auto c = seeded();
    rc = runAll(*c, {"mi set wide", "mi register imputed y", "mi impute chained (regress) y = x z, add(2) rseed(2)"});
    const std::string* pat = c->eval.rStrings.find("pattern");
    const std::string* uv = c->eval.rStrings.find("uvmethods");
    w2check(rc == "0" && pat != nullptr && *pat == "monotone" && uv != nullptr && *uv == "regress" &&
                rScalar(*c, "burnin") == 0 && rScalar(*c, "M") == 2,
            "mi impute chained (regress), monotone: r(pattern) monotone, r(burnin) 0, r(M) 2. Got " + rc);
    auto c2 = seeded();
    rc = runAll(*c2, {"replace x = . in 2/5", "mi set mlong", "mi register imputed y x",
                      "mi impute chained (regress) y (pmm, knn(2)) x = z, add(1) rseed(3) burnin(3)"});
    const bool arbitrary = rScalar(*c2, "burnin") == 3 && c2->eval.rStrings.find("pattern") == nullptr;
    if (rc == "0") rc = runAll(*c2, {"count if _mi_m == 1 & (missing(y) | missing(x))"});
    w2check(rc == "0" && rScalar(*c2, "N") == 0 && arbitrary,
            "mi impute chained, arbitrary pattern: burnin(3) cycles fill y and x in m=1. Got " + rc);
  }
  {
    // mi impute mvn: EM is deterministic -- bank 344c75e2 (auto, price missing in
    // 1/6, mpg in 5/9, `mi impute mvn price mpg = weight, add(2) rseed(1)`):
    // r(niter_em) 5, r(llobs_em) -687.5903493251066, r(N_e_em) 72, r(N_mis_em) 7,
    // r(N_S_em) 3, r(N_pat) (3, 24, 65), r(_N_e) (65, 4, 3, 2), r(ivarsorder) "mpg
    // price", r(Beta_em)[1,1] 2.097508001359163, r(Sigma_em)[1,2] -679.7955506934216,
    // r(Sigma0_em)[1,1] 6551815.2748002475.
    auto s = std::make_unique<piet::SessionState>(workdir);
    std::string rc = runAll(*s, {"clear", "set obs 74"});
    static const double price[74] = {
        4099, 4749, 3799, 4816, 7827, 5788, 4453, 5189, 10372, 4082, 11385, 14500, 15906, 3299, 5705,
        4504, 5104, 3667, 3955, 3984, 4010, 5886, 6342, 4389, 4187, 11497, 13594, 13466, 3829, 5379,
        6165, 4516, 6303, 3291, 8814, 5172, 4733, 4890, 4181, 4195, 10371, 4647, 4425, 4482, 6486,
        4060, 5798, 4934, 5222, 4723, 4424, 4172, 9690, 6295, 9735, 6229, 4589, 5079, 8129, 4296,
        5799, 4499, 3995, 12990, 3895, 3798, 5899, 3748, 5719, 7140, 5397, 4697, 6850, 11995};
    static const double mpg[74] = {22, 17, 22, 20, 15, 18, 26, 20, 16, 19, 14, 14, 21, 29, 16, 22, 22, 24, 19,
                                   30, 18, 16, 17, 28, 21, 12, 12, 14, 22, 14, 15, 18, 14, 20, 21, 19, 19, 18,
                                   19, 24, 16, 28, 34, 25, 26, 18, 18, 18, 19, 19, 19, 24, 17, 23, 25, 23, 35,
                                   24, 21, 21, 25, 28, 30, 14, 26, 35, 18, 31, 18, 23, 41, 25, 25, 17};
    static const double weight[74] = {
        2930, 3350, 2640, 3250, 4080, 3670, 2230, 3280, 3880, 3400, 4330, 3900, 4290, 2110, 3690,
        3180, 3220, 2750, 3430, 2120, 3600, 3600, 3740, 1800, 2650, 4840, 4720, 3830, 2580, 4060,
        3720, 3370, 4130, 2830, 4060, 3310, 3300, 3690, 3370, 2730, 4030, 3260, 1800, 2200, 2520,
        3330, 3700, 3470, 3210, 3200, 3420, 2690, 2830, 2070, 2650, 2370, 2020, 2280, 2750, 2130,
        2240, 1760, 1980, 3420, 1830, 2050, 2410, 2200, 2670, 2160, 2040, 1930, 1990, 3170};
    std::vector<double> vp(price, price + 74), vm(mpg, mpg + 74), vw(weight, weight + 74);
    nlohmann::ordered_json e;
    bool ok = piet::handlers::e3::writeColumn(*s, "price", vp, &e) && piet::handlers::e3::writeColumn(*s, "mpg", vm, &e) &&
              piet::handlers::e3::writeColumn(*s, "weight", vw, &e);
    rc = runAll(*s, {"replace price = . in 1/6", "replace mpg = . in 5/9", "mi set wide",
                     "mi register imputed price mpg", "mi impute mvn price mpg = weight, add(2) rseed(1)"});
    const auto* be = s->eval.findClassMatrix('r', "Beta_em");
    const auto* se = s->eval.findClassMatrix('r', "Sigma_em");
    const auto* s0 = s->eval.findClassMatrix('r', "Sigma0_em");
    const auto* npat = s->eval.findClassMatrix('r', "N_pat");
    const auto* nE = s->eval.findClassMatrix('r', "_N_e");
    const std::string* ord = s->eval.rStrings.find("ivarsorder");
    auto rel = [](double a, double b) { return std::fabs(a - b) / std::fabs(b); };
    w2check(ok && rc == "0" && rScalar(*s, "niter_em") == 5 && rel(rScalar(*s, "llobs_em"), -687.5903493251066) < 1e-12 &&
                rScalar(*s, "N_e_em") == 72 && rScalar(*s, "N_mis_em") == 7 && rScalar(*s, "N_S_em") == 3 &&
                npat != nullptr && npat->data[0] == std::vector<double>({3, 24, 65}) && nE != nullptr &&
                nE->data[0] == std::vector<double>({65, 4, 3, 2}) && ord != nullptr && *ord == "mpg price" &&
                be != nullptr && rel(be->data[0][0], 2.097508001359163) < 1e-10 && se != nullptr &&
                rel(se->data[0][1], -679.7955506934216) < 1e-9 && s0 != nullptr &&
                rel(s0->data[0][0], 6551815.2748002475) < 1e-12,
            "mi impute mvn: EM results are Stata's (bank 344c75e2). Got " + rc);
  }
  // m15 S12a round 4. No bank cell covers these; the expected behaviour is the
  // shipped ado's and the manual's (named per arm).
  auto textOf = [](const nlohmann::ordered_json& blocks) {
    std::string t;
    auto one = [&t](const nlohmann::ordered_json& b) {
      if (b.is_object()) t += b.value("text", std::string()) + b.value("message", std::string()) + "\n";
    };
    if (blocks.is_array())
      for (const auto& b : blocks) one(b);
    else
      one(blocks);
    return t;
  };
  auto rcText = [&rcOf, &textOf](piet::SessionState& s, const char* line, std::string* text) {
    const auto out = piet::dispatch(line, s);
    *text = textOf(out);
    return rcOf(out);
  };
  {
    // Chained: the other imputation variables enter each equation in
    // imputation order (most observed first), which is also the fit's column
    // order ([MI] mi impute chained, Methods and formulas (3); its example:
    // `age: regress age i.smokes i.hightar bmi ...`). g(2) y(3) x(4) missing,
    // not nested.
    auto s = seeded();
    std::string t;
    std::string rc = runAll(*s, {"replace x = . in 4/7", "replace g = . in 2", "replace g = . in 9", "mi set wide",
                                 "mi register imputed y x g"});
    if (rc == "0")
      rc = rcText(*s, "mi impute chained (regress) y x (logit) g = z, add(1) rseed(4) burnin(2)", &t);
    w2check(rc == "0" && t.find("\n                 g: logit g y x z\n") != std::string::npos &&
                t.find("\n                 y: regress y i.g x z\n") != std::string::npos &&
                t.find("\n                 x: regress x i.g y z\n") != std::string::npos,
            "mi impute chained: full conditionals list the others in imputation order. Got " + rc + " " + t);
    // A monotone pattern adds each imputed variable to the BEGINNING of the
    // next equation ([MI] mi impute monotone, Methods and formulas step 1; its
    // example `age: regress age bmi i.hightar i.smokes ...`).
    auto m = seeded();
    rc = runAll(*m, {"generate double w = x + z", "replace x = . in 1/5", "replace w = . in 1/7", "mi set wide",
                     "mi register imputed w x y"});
    if (rc == "0") rc = rcText(*m, "mi impute chained (regress) w x y = z, add(1) rseed(4)", &t);
    w2check(rc == "0" && t.find("\n                 y: regress y z\n") != std::string::npos &&
                t.find("\n                 x: regress x y z\n") != std::string::npos &&
                t.find("\n                 w: regress w x y z\n") != std::string::npos,
            "mi impute chained, monotone: the most recently imputed variable comes first. Got " + rc + " " + t);
  }
  {
    // A variable without a soft missing value is not imputed
    // (u_mi_impute_note_nomiss.ado, u_mi_impute.ado): univariate -- the note,
    // rc 0, no imputation added (M and r(M) stay 0, r(M_add) 0); chained -- the
    // variable leaves the chain but stays a predictor, so registering a
    // complete x as imputed changes nothing (reviewer repro ch2 / ch3).
    for (const char* cmd : {"mi impute pmm x = z, add(1) rseed(1) knn(3)", "mi impute regress x = z, add(1) rseed(1)",
                            "mi impute logit g = z, add(1) rseed(1)"}) {
      auto s = seeded();
      std::string t;
      std::string rc = runAll(*s, {"mi set wide", "mi register imputed x g"});
      if (rc == "0") rc = rcText(*s, cmd, &t);
      const std::string v = std::string(cmd).find(" g =") != std::string::npos ? "g" : "x";
      w2check(rc == "0" && rScalar(*s, "M") == 0 && rScalar(*s, "M_add") == 0 && !s->datastore()->has("_1_" + v) &&
                  t.find("note: variable " + v + " contains no soft missing (.) values\n(imputation variable is "
                         "complete; imputing nothing)") != std::string::npos,
              std::string("`") + cmd + "` on a complete variable: the note, rc 0, M 0. Got " + rc + " " + t);
    }
    auto a = seeded();
    auto b = seeded();
    std::string t;
    std::string rc = runAll(*a, {"mi set wide", "mi register imputed y", "mi impute chained (regress) y = x z, add(1) rseed(5)"});
    std::string rc2 = runAll(*b, {"mi set wide", "mi register imputed y x"});
    if (rc2 == "0") rc2 = rcText(*b, "mi impute chained (regress) y x = z, add(1) rseed(5)", &t);
    bool same = rc == "0" && rc2 == "0" && a->datastore()->has("_1_y") && b->datastore()->has("_1_y");
    for (int i = 0; same && i < 3; ++i) same = a->datastore()->col("_1_y").f64()[i] == b->datastore()->col("_1_y").f64()[i];
    w2check(same && t.find("note: variable x contains no soft missing (.) values; imputing nothing\n") != std::string::npos &&
                t.find("\n                 y: regress y x z\n") != std::string::npos,
            "mi impute chained: a complete imputation variable leaves the chain and the imputations are unchanged. Got " +
                rc + " " + rc2 + " " + t);
    auto c = seeded();
    rc = runAll(*c, {"mi set wide", "mi register imputed x z"});
    if (rc == "0") rc = rcText(*c, "mi impute chained (regress) x z, add(1)", &t);
    w2check(rc == "0" && rScalar(*c, "M") == 0 && rScalar(*c, "M_add") == 0 &&
                t.find("note: variables x z contain no soft missing (.) values\n(imputation variables are complete; "
                       "imputing nothing)") != std::string::npos,
            "mi impute chained with every variable complete imputes nothing. Got " + rc + " " + t);
  }
  {
    // Perfect prediction (u_mi_impute_cmd__uvmethod_init.ado): logit's own
    // r(2000) passes through (complete separation, as PIET's `logit` refuses
    // it), a perfect predictor logit drops (an e(rules) row) is r(498), and a
    // finite maximum with one far observation imputes (reviewer repros sep /
    // uv2); ologit's completely determined observations (e(N_cd) > 0) are r(498).
    auto s = std::make_unique<piet::SessionState>(workdir);
    std::string t, tl;
    std::string rc = runAll(*s, {"clear", "set obs 40", "generate x = _n", "generate z = mod(_n*7,5)",
                                 "generate y = x > 20", "generate ym = y", "replace ym = . in 1/3",
                                 "generate d = x > 30", "generate y2 = cond(d, 1, mod(_n,2))", "generate ym2 = y2",
                                 "replace ym2 = . in 1/3",
                                 "generate o = cond(x > 25, 3, cond(x > 12, 2, 1))", "generate om = o",
                                 "replace om = . in 1/3", "mi set wide", "mi register imputed ym ym2 om"});
    const std::string lrc = rcText(*s, "logit ym x", &tl);
    const std::string rc1 = rcText(*s, "mi impute logit ym = x, add(1) rseed(1)", &t);
    w2check(rc == "0" && lrc == "2000" && rc1 == "2000" &&
                t.find("outcome = x > 20 predicts data perfectly") != std::string::npos &&
                tl.find("outcome = x > 20 predicts data perfectly") != std::string::npos,
            "mi impute logit, complete separation: logit's r(2000) and message. Got " + rc + " " + lrc + " " + rc1 +
                " " + t);
    const std::string rc2 = rcText(*s, "mi impute logit ym2 = d z, add(1) rseed(1)", &t);
    w2check(rc2 == "498" && t.find("perfect predictor(s) detected") != std::string::npos,
            "mi impute logit, d != 0 predicts success perfectly: r(498). Got " + rc2 + " " + t);
    const std::string rc3 = rcText(*s, "mi impute ologit om = x, add(1) rseed(1)", &t);
    w2check(rc3 == "498", "mi impute ologit, completely determined observations: r(498). Got " + rc3 + " " + t);
    auto u = std::make_unique<piet::SessionState>(workdir);
    rc = runAll(*u, {"clear", "set obs 40", "generate x = (_n-20)/5", "generate y = mod(_n,3)==0 | x>1",
                     "replace y = 0 if _n==38", "replace y = 1 if _n==3", "replace x = 100 in 40",
                     "replace y = 1 in 40", "generate ym = y", "replace ym = . in 1/4", "mi set wide",
                     "mi register imputed ym", "mi impute logit ym = x, add(1) rseed(1)"});
    w2check(rc == "0" && rScalar(*u, "M") == 1, "mi impute logit, a finite maximum with a far observation imputes. Got " + rc);
  }
  {
    // init(): monotone (the default) runs; random is ignored with a note on a
    // monotone pattern and refused by name otherwise (not implemented); any
    // other word is r(198) (u_mi_impute_cmd_chained_parse.ado,
    // u_mi_impute_sequential_parse.ado).
    auto s = seeded();
    std::string t;
    std::string rc = runAll(*s, {"mi set wide", "mi register imputed y x",
                                 "mi impute chained (regress) y = x z, add(1) rseed(5) init(monotone)"});
    w2check(rc == "0", "mi impute chained, init(monotone) runs. Got " + rc);
    rc = rcText(*s, "mi impute chained (regress) y = x z, add(1) rseed(5) init(random)", &t);
    w2check(rc == "0" && t.find("note: option init(random) ignored.\nnote: missing-value pattern is monotone") !=
                             std::string::npos,
            "mi impute chained, init(random) on a monotone pattern: ignored with the note. Got " + rc + " " + t);
    rc = runAll(*s, {"mi impute chained (regress) y = x z, add(1) init(zz)"});
    w2check(rc == "mi impute chained (regress) y = x z, add(1) init(zz) -> 198", "init(zz) is r(198). Got " + rc);
    rc = runAll(*s, {"replace x = . in 5/6"});
    rc = rcText(*s, "mi impute chained (regress) y x = z, add(1) rseed(5) init(random)", &t);
    w2check(t.find("init(random)") != std::string::npos && t.find("not implemented") != std::string::npos,
            "mi impute chained, init(random) on an arbitrary pattern is refused by name. Got " + rc + " " + t);
  }
  {
    // misstable nested takes exok and nopreserve only (misstable.ado); mvn's
    // initmcmc() holds `em` or initial-value matrices, so initmcmc(ac) is
    // refused as an option of those (u_mi_impute_cmd_mvn_parse.ado,
    // u_mi_impute_initmat.ado).
    auto s = seeded();
    std::string t;
    std::string rc = rcText(*s, "misstable nested, generate(zz)", &t);
    w2check(rc == "198" && t.find("option generate() not allowed") != std::string::npos,
            "misstable nested, generate() is r(198). Got " + rc + " " + t);
    rc = runAll(*s, {"replace x = . in 5/6", "mi set wide", "mi register imputed y x"});
    if (rc == "0") rc = rcText(*s, "mi impute mvn y x = z, add(1) initmcmc(ac)", &t);
    w2check(rc == "198" && t.find("Using supplied initial values ...") != std::string::npos &&
                t.find("option ac not allowed") != std::string::npos,
            "mi impute mvn, initmcmc(ac) is r(198) option ac not allowed. Got " + rc + " " + t);
  }
}
