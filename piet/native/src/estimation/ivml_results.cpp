// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// The stored results of ivprobit / ivtobit beyond e(b) and e(V).
//
// What is posted, and where Stata's value comes from (ivprobit.ado / ivtobit.ado,
// ivpostsigma.ado, ml's posting through moptimize; vs-stata bank b8ad8db9 `ivprobit
// foreign mpg (weight = length displacement)`, 7535132d `ivtobit mpg trunk (weight =
// length displacement), ll(17)`, 3972aaf8 with `i.rep78`, 3b360d83 with `i.foreign`,
// b4f0a6f7 `ivprobit ..., twostep`):
//   * the optimizer's settings (moptimize, nr, lf1, the evaluator's name), e(ic),
//     e(rc), e(ilog), e(gradient), e(k), e(rank), e(k_eq), e(k_dv), e(k_eq_model);
//   * the model test `test [#1]` (the structural slopes), the Wald test of
//     exogeneity (corr = 0, athrho's own ratio), e(endog_ct);
//   * e(Sigma), the covariance of the structural and reduced-form errors, and the
//     diparm() transforms the table prints: corr = tanh(athrho), sd = exp(lnsigma);
//   * the variable lists: e(depvar) the outcome then the endogenous regressor,
//     e(instd) = e(endog), e(insts) = e(exog) the reduced form's regressors as e(b)
//     names them, e(covariates) the structural regressors over the estimation sample,
//     e(exogvars) the exogenous regressors' variable names (margins);
//   * ivprobit: e(rules) of the perfect-prediction screen, e(N_cds) / e(N_cdf);
//     ivtobit: the censoring counts and limits;
//   * r(table): e(b)'s columns, normal reference, then one `_diparm1:` column per
//     transform (b, se and the transformed interval; z and p .b).
#include "ivml_results.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/distributions.h"  // z_critical, t_critical, betai
#include "piet/stata_format.h"   // fmt::general

namespace piet::handlers::ivml_detail {
namespace {

using ojson = nlohmann::ordered_json;

std::string eqOf(const std::string& col) {
  const size_t c = col.find(':');
  return c == std::string::npos ? std::string() : col.substr(0, c);
}

std::string termOf(const std::string& col) {
  const size_t c = col.find(':');
  return c == std::string::npos ? col : col.substr(c + 1);
}

// A factor-level term `<level>[b|o...].<var>`: its level, its marks and its variable.
struct FvTerm {
  bool isLevel = false;
  std::string level, marks, var;
};

FvTerm parseFvTerm(const std::string& term) {
  FvTerm t;
  if (term.find('#') != std::string::npos) return t;
  const size_t dot = term.find('.');
  if (dot == std::string::npos || dot == 0) return t;
  const std::string head = term.substr(0, dot);
  size_t i = 0;
  if (head[0] == '-') ++i;
  const size_t digits = i;
  while (i < head.size() && std::isdigit(static_cast<unsigned char>(head[i]))) ++i;
  if (i == digits) return t;
  t.level = head.substr(0, i);
  t.marks = head.substr(i);
  if (t.marks.find_first_not_of("bon") != std::string::npos) return t;
  t.var = term.substr(dot + 1);
  t.isLevel = true;
  return t;
}

// `2o.rep78` -> `2.rep78`, `o.mpg` -> `mpg`: the term as fvexpand lists it.
std::string withoutOmitMark(const std::string& term) {
  const FvTerm t = parseFvTerm(term);
  if (t.isLevel) {
    std::string marks = t.marks;
    marks.erase(std::remove(marks.begin(), marks.end(), 'o'), marks.end());
    return t.level + marks + "." + t.var;
  }
  if (term.rfind("o.", 0) == 0) return term.substr(2);
  return term;
}

// The variable names a term uses (`3.rep78` -> rep78, `c.x#i.g` -> x g).
std::vector<std::string> termVariables(const std::string& term) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= term.size()) {
    const size_t hash = std::min(term.find('#', start), term.size());
    std::string part = term.substr(start, hash - start);
    const size_t dot = part.rfind('.');
    if (dot != std::string::npos) part = part.substr(dot + 1);
    if (!part.empty()) out.push_back(part);
    start = hash + 1;
  }
  return out;
}

std::string joinWords(const std::vector<std::string>& v) {
  std::string s;
  for (const auto& w : v) {
    if (w.empty()) continue;
    if (!s.empty()) s += ' ';
    s += w;
  }
  return s;
}

// A limit as `=scalar()` prints it into a macro.
std::string limitText(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.15g", v);
  return buf;
}

double num(const ojson& raw, const char* key, double fallback) {
  return raw.contains(key) && raw[key].is_number() ? raw[key].get<double>() : fallback;
}

std::string padLeft(const std::string& s, size_t w) { return s.size() >= w ? s : std::string(w - s.size(), ' ') + s; }
std::string padRight(const std::string& s, size_t w) { return s.size() >= w ? s : s + std::string(w - s.size(), ' '); }

// regress's name column: 12 wide, right-aligned; a longer name keeps its first 10
// characters, `~` and its last one.
std::string stub(const std::string& name) {
  const std::string n = name.size() > 12 ? name.substr(0, 10) + "~" + name.substr(name.size() - 1) : name;
  return padLeft(n, 12);
}

std::string fixed(double v, int dec) {
  if (!std::isfinite(v)) return ".";
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.*f", dec, v);
  return buf;
}

std::string grouped(long long v) {
  std::string s = std::to_string(v < 0 ? -v : v), out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i > 0 && (s.size() - i) % 3 == 0) out += ',';
    out += s[i];
  }
  return v < 0 ? "-" + out : out;
}

// One first stage of the two-step estimator as `_regress` prints it under the
// `first` option (vs-stata bank aca74361 `ivprobit ..., twostep first`): the
// analysis-of-variance header and the coefficient table, t-based at `level`.
std::string firstStageRegressText(const ojson& fs, double level) {
  const ojson& names = fs.value("names", ojson::array());
  const ojson& b = fs.value("b", ojson::array());
  const ojson& se = fs.value("se", ojson::array());
  const double N = num(fs, "n_obs", std::nan("")), dfm = num(fs, "df_m", std::nan("")),
               dfr = num(fs, "df_r", std::nan("")), rss = num(fs, "rss", std::nan("")),
               tss = num(fs, "tss", std::nan(""));
  const double mss = tss - rss;
  const double F = (mss / dfm) / (rss / dfr);
  const double pF = cecon::betai(dfr / 2.0, dfm / 2.0, dfr / (dfr + dfm * F));
  const double r2 = mss / tss, r2a = 1.0 - (1.0 - r2) * (N - 1.0) / dfr;
  const double rmse = std::sqrt(rss / dfr);
  const auto ss = [](double v) { return piet::fmt::general(v, 11, 0); };
  const auto key = [](const std::string& k, const std::string& v) {
    return "   " + padRight(k, 16) + "=" + padLeft(v, 10);
  };
  std::vector<std::string> lines;
  lines.push_back("      Source |       SS           df       MS      Number of obs   =" +
                  padLeft(grouped(static_cast<long long>(N)), 10));
  lines.push_back("-------------+----------------------------------" +
                  key("F(" + std::to_string(static_cast<long long>(dfm)) + ", " +
                          std::to_string(static_cast<long long>(dfr)) + ")",
                      fixed(F, 2)));
  lines.push_back("       Model |" + padLeft(ss(mss), 12) + padLeft(grouped(static_cast<long long>(dfm)), 10) +
                  padLeft(ss(mss / dfm), 12) + key("Prob > F", fixed(pF, 4)));
  lines.push_back("    Residual |" + padLeft(ss(rss), 12) + padLeft(grouped(static_cast<long long>(dfr)), 10) +
                  padLeft(ss(rss / dfr), 12) + key("R-squared", fixed(r2, 4)));
  lines.push_back("-------------+----------------------------------" + key("Adj R-squared", fixed(r2a, 4)));
  lines.push_back("       Total |" + padLeft(ss(tss), 12) + padLeft(grouped(static_cast<long long>(N - 1)), 10) +
                  padLeft(ss(tss / (N - 1.0)), 12) + key("Root MSE", piet::fmt::general(rmse, 10, 5)));
  lines.push_back("");
  lines.push_back(std::string(78, '-'));
  char lv[16];
  std::snprintf(lv, sizeof(lv), "%g", level);
  lines.push_back(stub(fs.value("depvar", std::string())) + " | Coefficient  Std. err.      t    P>|t|     [" +
                  lv + "% conf. interval]");
  lines.push_back(std::string(13, '-') + "+" + std::string(64, '-'));
  const double tc = cecon::t_critical(level == 95.0 ? 0.05 : 1.0 - level / 100.0, dfr);
  const auto cell = [](double v) { return piet::fmt::general(v, 9, 0); };
  for (size_t j = 0; j < names.size() && j < b.size() && j < se.size(); ++j) {
    const double bj = b[j].get<double>(), sj = se[j].get<double>();
    const double t = bj / sj;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%9.2f%8.3f", t, cecon::t_twosided_pvalue(t, dfr));
    lines.push_back(stub(names[j].get<std::string>()) + " |" + padLeft(cell(bj), 11) + padLeft(cell(sj), 11) + buf +
                    padLeft(cell(bj - tc * sj), 13) + padLeft(cell(bj + tc * sj), 12));
  }
  lines.push_back(std::string(78, '-'));
  std::string out;
  for (const auto& l : lines) out += (out.empty() ? "" : "\n") + l;
  return out;
}

}  // namespace

void postIvMlResults(SessionState& session, ojson& block, const ojson& raw, const IvMlPostSpec& spec) {
  if (!raw.contains("e_b") || !raw["e_b"].is_object() || !raw.contains("e_V") || !raw["e_V"].is_object())
    return;
  const ojson& ebNames = raw["e_b"].value("names", ojson::array());
  const ojson& ebValues = raw["e_b"].value("values", ojson::array());
  const ojson& evRows = raw["e_V"].value("matrix", ojson::array());
  const size_t k = ebNames.size();
  if (k == 0 || ebValues.size() != k || evRows.size() != k) return;
  std::vector<std::string> cols;
  std::vector<double> b, se;
  for (size_t j = 0; j < k; ++j) {
    if (!ebNames[j].is_string() || !ebValues[j].is_number() || !evRows[j].is_array() ||
        evRows[j].size() != k || !evRows[j][j].is_number())
      return;
    cols.push_back(ebNames[j].get<std::string>());
    b.push_back(ebValues[j].get<double>());
    const double v = evRows[j][j].get<double>();
    se.push_back(v > 0.0 ? std::sqrt(v) : 0.0);
  }
  const bool tobit = spec.cmd == "ivtobit";
  const bool robustLike = spec.vce == "robust" || spec.vce == "cluster";

  const auto setS = [&session](const std::string& name, const std::string& v) {
    session.eval.setEString(name, v);
    session.noteEOnFit(name);
  };
  const auto setN = [&session](const std::string& name, double v) {
    session.eval.setEScalar(name, v);
    session.noteEOnFit(name);
  };
  const auto putM = [&session](const std::string& name, eval::EvalMatrix m) {
    auto& store = session.eval.eMatrices;
    store.erase(std::remove_if(store.begin(), store.end(),
                               [&name](const auto& p) { return p.first == name; }),
                store.end());
    store.emplace_back(name, std::move(m));
    session.noteEOnFit(name);
  };

  // ---- equations of e(b) ----
  std::vector<std::string> endog;
  for (const auto& e : raw.value("endogenous", ojson::array()))
    if (e.is_string()) endog.push_back(e.get<std::string>());
  if (endog.empty()) return;
  std::string y = spec.twostep ? std::string() : eqOf(cols[0]);
  if (!spec.twostep && y.empty()) return;
  std::vector<std::string> structural, reduced;  // terms, _cons excluded
  for (const auto& c : cols) {
    const std::string eq = eqOf(c), term = termOf(c);
    if (term == "_cons" || (!c.empty() && c[0] == '/')) continue;
    if (spec.twostep || eq == y) structural.push_back(term);
    else if (eq == endog[0]) reduced.push_back(term);
  }

  // ---- variable lists ----
  // e(covariates): the structural regressors as fvexpand lists them over the
  // estimation sample. A factor level whose rows a perfect-prediction rule took out
  // is no longer there, and when that was the base level the first remaining level
  // becomes the base (bank 3972aaf8: e(b) `1b.rep78 2o.rep78 3.rep78 4.rep78
  // 5o.rep78`, e(covariates) `weight 3b.rep78 4.rep78 5.rep78`).
  std::set<std::string> emptied;
  {
    const ojson& rr = raw.value("rules", ojson::array());
    const ojson& rn = raw.value("rules_names", ojson::array());
    for (size_t r = 0; r < rr.size() && r < rn.size(); ++r)
      if (rr[r].is_array() && !rr[r].empty() && rr[r][0].is_number() && rr[r][0].get<double>() == 1.0 &&
          rn[r].is_string()) {
        const FvTerm t = parseFvTerm(rn[r].get<std::string>());
        if (t.isLevel) emptied.insert(t.level + "." + t.var);
      }
  }
  std::vector<std::string> covariates;
  {
    std::set<std::string> baseMoved;  // factors whose base level was emptied
    for (const auto& term : structural) {
      const FvTerm t = parseFvTerm(term);
      if (t.isLevel && emptied.count(t.level + "." + t.var) && t.marks.find('b') != std::string::npos)
        baseMoved.insert(t.var);
    }
    std::set<std::string> baseGiven;
    for (const auto& term : structural) {
      const FvTerm t = parseFvTerm(term);
      if (!t.isLevel) {
        covariates.push_back(withoutOmitMark(term));
        continue;
      }
      if (emptied.count(t.level + "." + t.var)) continue;
      if (baseMoved.count(t.var) && !baseGiven.count(t.var)) {
        covariates.push_back(t.level + "b." + t.var);
        baseGiven.insert(t.var);
        continue;
      }
      covariates.push_back(withoutOmitMark(term));
    }
  }
  std::vector<std::string> exogvars;
  for (const auto& term : structural) {
    if (std::find(endog.begin(), endog.end(), term) != endog.end()) continue;
    for (const auto& v : termVariables(term))
      if (std::find(exogvars.begin(), exogvars.end(), v) == exogvars.end()) exogvars.push_back(v);
  }
  std::string insts;
  if (spec.twostep) {
    std::vector<std::string> ex;
    for (const auto& e : raw.value("exogenous", ojson::array()))
      if (e.is_string()) ex.push_back(e.get<std::string>());
    insts = joinWords(ex);
  } else {
    insts = joinWords(reduced);
  }

  setS("covariates", joinWords(covariates));
  setS("exogvars", joinWords(exogvars));
  setS("instd", joinWords(endog));
  setS("endog", joinWords(endog));
  setS("insts", insts);
  setS("exog", insts);
  if (!spec.twostep) setS("depvar", y + " " + joinWords(endog));
  setS("chi2type", "Wald");
  setS("footnote", spec.cmd + "_footnote");
  setS("estat_cmd", spec.cmd + "_estat");
  setS("predict", spec.cmd + "_p");
  setS("margins_prolog", "_dgpasf_prolog");
  setS("margins_epilog", "_dgpasf_epilog");
  setS("marginsok", tobit ? "XB E(passthru) Pr(passthru) YStar(passthru) asf fixedasf default "
                            "STRuctural Mean fix(passthru) base(passthru) TARGet(passthru)"
                          : "asf fixedasf Pr XB default STRuctural fix(passthru) base(passthru) "
                            "TARGet(passthru)");
  setN("version", session.callerVersion > 0.0 ? session.callerVersion : 19.5);

  // ivprobit's e(rules): the perfect-prediction screen's rows (twostep: the
  // structural screen's, then the reduced form's).
  if (!tobit && raw.contains("rules") && raw["rules"].is_array() && !raw["rules"].empty()) {
    eval::EvalMatrix m;
    const ojson& rn = raw.value("rules_names", ojson::array());
    size_t r = 0;
    for (const auto& row : raw["rules"]) {
      std::vector<double> cells;
      if (row.is_array())
        for (const auto& c : row) cells.push_back(c.is_number() ? c.get<double>() : 0.0);
      cells.resize(4, 0.0);
      m.data.push_back(std::move(cells));
      m.rownames.push_back(r < rn.size() && rn[r].is_string() ? rn[r].get<std::string>()
                                                              : "r" + std::to_string(r + 1));
      ++r;
    }
    m.colnames = {"c1", "c2", "c3", "c4"};
    putM("rules", std::move(m));
  }

  // ---- r(table) ----
  const double level = raw.contains("level") && raw["level"].is_number() ? raw["level"].get<double>()
                                                                          : static_cast<double>(session.level);
  const double crit = cecon::z_critical(level == 95.0 ? 0.05 : 1.0 - level / 100.0);
  ojson rcols = ojson::array();
  for (size_t j = 0; j < k; ++j) {
    if (!(se[j] > 0.0)) {
      // A base or omitted term; otherwise a parameter the generalized inverse of a
      // fit that ended non-concave dropped: its estimate, every statistic missing.
      const FvTerm t = parseFvTerm(termOf(cols[j]));
      const bool marked = (t.isLevel && t.marks.find_first_of("bo") != std::string::npos) ||
                          termOf(cols[j]).rfind("o.", 0) == 0;
      if (marked) rcols.push_back(ojson{{"name", cols[j]}, {"omitted", true}});
      else rcols.push_back(ojson{{"name", cols[j]}, {"b", b[j]}, {"se_missing", true}});
      continue;
    }
    const double z = b[j] / se[j];
    rcols.push_back(ojson{{"name", cols[j]}, {"b", b[j]}, {"se", se[j]}, {"z", z},
                          {"p", std::erfc(std::fabs(z) / std::sqrt(2.0))},
                          {"ci_lo", b[j] - crit * se[j]}, {"ci_hi", b[j] + crit * se[j]}});
  }
  ojson diparms = ojson::array();

  size_t marked = 0;  // base and omitted columns: automatic constraints
  for (const auto& c : cols) {
    const FvTerm t = parseFvTerm(termOf(c));
    if ((t.isLevel && t.marks.find_first_of("bo") != std::string::npos) || termOf(c).rfind("o.", 0) == 0)
      ++marked;
  }
  // ivtobit's censoring counts and limits, and the counts its main program posts
  // after either estimator (ivtobit.ado; bank 991ddaf9 `..., ll(17) twostep`).
  if (tobit) {
    setN("N_unc", num(raw, "n_uncensored", 0.0));
    setN("N_lc", num(raw, "n_left_censored", 0.0));
    setN("N_rc", num(raw, "n_right_censored", 0.0));
    const double ll = num(raw, "tobit_ll", std::nan("")), ul = num(raw, "tobit_ul", std::nan(""));
    setN("llopt", ll);
    setN("ulopt", ul);
    setN("tobitll", ll);
    setN("tobitul", ul);
    setS("limit_l", spec.llGiven ? limitText(ll) : "-inf");
    setS("limit_u", spec.ulGiven ? limitText(ul) : "+inf");
    setN("endog_ct", static_cast<double>(endog.size()));
    // makecns after the fit counts the base and omitted columns and posts them as
    // e(Cns), one row `_b[col] = 0` each (bank 3b360d83: rows for mpg:0b.foreign and
    // weight:0b.foreign, columns e(b)'s then _Cns:_r).
    setN("k_autoCns", static_cast<double>(marked));
    if (marked > 0) {
      eval::EvalMatrix cns;
      cns.colnames = cols;
      cns.colnames.push_back("_Cns:_r");
      for (size_t j = 0; j < k; ++j) {
        const FvTerm t = parseFvTerm(termOf(cols[j]));
        if (!((t.isLevel && t.marks.find_first_of("bo") != std::string::npos) ||
              termOf(cols[j]).rfind("o.", 0) == 0))
          continue;
        std::vector<double> row(k + 1, 0.0);
        row[j] = 1.0;
        cns.data.push_back(std::move(row));
        cns.rownames.push_back("r" + std::to_string(cns.data.size()));
      }
      putM("Cns", std::move(cns));
    }
    setN("rank", num(raw, "rank", static_cast<double>(k - marked)));
  }
  if (spec.twostep) {
    block["rtable_cols"] = rcols;
    if (session.lastEstBlock.has_value()) (*session.lastEstBlock)["rtable_cols"] = rcols;
    // `first`: the first-stage regressions print above the two-step table (the
    // block's `preamble`, console.js; ivprobit's title is lower case, ivtobit's not).
    const ojson& stages = raw.value("first_stages", ojson::array());
    if (spec.first && stages.is_array() && !stages.empty()) {
      ojson pre = ojson::array();
      pre.push_back(std::string(tobit ? "First" : "first") + "-stage regression" +
                    (stages.size() > 1 ? "s" : ""));
      for (const auto& fs : stages) pre.push_back(firstStageRegressText(fs, level));
      block["preamble"] = pre;
    }
    return;
  }

  // ---- the ML fit ----
  const auto at = [&cols](const std::string& name) -> std::optional<size_t> {
    const auto it = std::find(cols.begin(), cols.end(), name);
    if (it == cols.end()) return std::nullopt;
    return static_cast<size_t>(it - cols.begin());
  };
  const std::optional<size_t> iAth = at("/athrho2_1"), iSv = at("/lnsigma2"),
                              iSu = tobit ? at("/lnsigma1") : std::nullopt;
  if (!iAth || !iSv || (tobit && !iSu)) return;
  const std::string ey = "e." + y, ee = "e." + endog[0];
  const double rho = std::tanh(b[*iAth]), sv = std::exp(b[*iSv]);
  const double su = tobit ? std::exp(b[*iSu]) : 1.0;

  // the diparm() transforms, in the order the table prints them
  setS("diparm1", "athrho2_1, label(\"corr(" + ee + "," + ey +
                      ")\") function(tanh(@)) derivative(1/cosh(@)^2)");
  if (tobit)
    setS("diparm2", "lnsigma1, label(\"sd(" + ey + ")\") function(exp(@)) derivative(exp(@))");
  setS(tobit ? "diparm3" : "diparm2",
       "lnsigma2, label(\"sd(" + ee + ")\") function(exp(@)) derivative(exp(@))");
  {
    const double sa = se[*iAth];
    // A transform of a parameter the generalized inverse dropped keeps its value;
    // its se and interval are missing.
    const auto withoutSe = [](ojson row) {
      row["se"] = nullptr;
      row["ci_lo"] = nullptr;
      row["ci_hi"] = nullptr;
      return row;
    };
    ojson corrRow{{"name", "_diparm1:corr(" + ee + "," + ey + ")"},
                  {"b", rho},
                  {"se", (1.0 - rho * rho) * sa},
                  {"ci_lo", std::tanh(b[*iAth] - crit * sa)},
                  {"ci_hi", std::tanh(b[*iAth] + crit * sa)}};
    diparms.push_back(sa > 0.0 ? corrRow : withoutSe(corrRow));
    const auto sdRow = [&](size_t i, const std::string& label) {
      const double s = se[i], v = std::exp(b[i]);
      ojson row{{"name", "_diparm1:sd(" + label + ")"},
                {"b", v},
                {"se", v * s},
                {"ci_lo", std::exp(b[i] - crit * s)},
                {"ci_hi", std::exp(b[i] + crit * s)}};
      return s > 0.0 ? row : withoutSe(row);
    };
    if (tobit) diparms.push_back(sdRow(*iSu, ey));
    diparms.push_back(sdRow(*iSv, ee));
  }
  // `first`: the table shows every equation -- the structural one, the reduced form,
  // the ancillary parameters in their own metric and their transforms -- where the
  // default shows the structural equation alone (vs-stata bank 58e5a2c8 `ivprobit
  // ..., first`). Drawn as one sub-table per equation, as heckman's.
  if (spec.first) {
    const auto row = [](const ojson& c, const std::string& name) {
      if (c.value("omitted", false))
        return ojson{{"name", name}, {"b", 0.0}, {"se", nullptr}, {"t", nullptr}, {"p", nullptr},
                     {"ci_lo", nullptr}, {"ci_hi", nullptr}};
      if (c.value("se_missing", false))
        return ojson{{"name", name}, {"b", c.value("b", 0.0)}, {"se", nullptr}, {"t", nullptr}, {"p", nullptr},
                     {"ci_lo", nullptr}, {"ci_hi", nullptr}, {"se_missing", true}};
      return ojson{{"name", name}, {"b", c["b"]}, {"se", c["se"]}, {"t", c.value("z", ojson())},
                   {"p", c.value("p", ojson())}, {"ci_lo", c["ci_lo"]}, {"ci_hi", c["ci_hi"]}};
    };
    ojson eqY = ojson::array(), eqE = ojson::array(), eqA = ojson::array();
    std::string ancillary;
    for (const auto& c : rcols) {
      const std::string full = c.value("name", std::string());
      if (!full.empty() && full[0] == '/') {
        eqA.push_back(row(c, full));
        ancillary += (ancillary.empty() ? "" : " ") + full;
      } else if (eqOf(full) == y) {
        eqY.push_back(row(c, termOf(full)));
      } else {
        eqE.push_back(row(c, termOf(full)));
      }
    }
    for (const auto& d : diparms) {
      ojson r{{"name", termOf(d.value("name", std::string()))}, {"b", d["b"]}, {"se", d["se"]},
              {"t", nullptr}, {"p", nullptr}, {"ci_lo", d["ci_lo"]}, {"ci_hi", d["ci_hi"]}};
      if (d["se"].is_null()) {  // `.` for se and the interval; a transform has no test
        r["se_missing"] = true;
        r["no_test"] = true;
      }
      eqA.push_back(std::move(r));
    }
    const auto eq = [](const std::string& dv, const ojson& rows) {
      return ojson{{"depvar", dv}, {"coeftable", rows}, {"r2", nullptr}, {"r2_within", nullptr},
                   {"dof_resid", nullptr}};
    };
    block["outcomes"] = ojson::array({eq(y, eqY), eq(endog[0], eqE), eq(ancillary, eqA)});
  }
  // The table's rows of a parameter the generalized inverse dropped print `.` for
  // every statistic (bank 2eb95e73, group rep78 == 5: `weight | .0084858  .  .  .  .  .`).
  {
    std::set<std::string> dropped;
    for (const auto& c : rcols)
      if (c.value("se_missing", false) && eqOf(c.value("name", std::string())) == y)
        dropped.insert(termOf(c.value("name", std::string())));
    if (!dropped.empty() && block.contains("coeftable") && block["coeftable"].is_array())
      for (auto& row : block["coeftable"])
        if (row.is_object() && dropped.count(row.value("name", std::string()))) {
          for (const char* key : {"se", "t", "z", "p", "ci_lo", "ci_hi"})
            if (row.contains(key)) row[key] = nullptr;
          row["se_missing"] = true;
        }
  }
  block["rtable_cols"] = rcols;
  block["rtable_diparm"] = diparms;
  if (session.lastEstBlock.has_value()) {
    (*session.lastEstBlock)["rtable_cols"] = rcols;
    (*session.lastEstBlock)["rtable_diparm"] = diparms;
  }

  // e(Sigma): the covariance of (structural error, reduced-form error).
  {
    eval::EvalMatrix m;
    m.rownames = {ey, ee};
    m.colnames = {ey, ee};
    const double c = rho * su * sv;
    m.data = {{su * su, c}, {c, sv * sv}};
    putM("Sigma", std::move(m));
  }

  setS("method", "ml");
  setS("title", tobit ? "Tobit model with endogenous regressors" : "Probit model with endogenous regressors");
  setS("opt", "moptimize");
  setS("which", "max");
  setS("technique", "nr");
  setS("ml_method", "lf1");
  setS("user", tobit ? "ivtobit_eval()" : "ivfprobit_eval()");
  setS("singularHmethod", "m-marquardt");
  setS("deriv_useminbound", "off");
  setS("crittype", robustLike ? "log pseudolikelihood" : "log likelihood");
  if (spec.vce.empty()) session.eval.setEString("vce", "oim");

  std::set<std::string> eqs;
  size_t free = 0;
  for (const auto& c : cols) {
    if (!c.empty() && c[0] == '/') ++free;
    else eqs.insert(eqOf(c));
  }
  setN("k", static_cast<double>(k));
  if (!tobit) {
    setN("rank", num(raw, "rank", static_cast<double>(k - marked)));
    setN("k_autoCns", 0.0);  // ivprobit's own count: 0 without constraints()
    setN("endog_ct", static_cast<double>(endog.size()));
  }
  setN("k_eq", static_cast<double>(eqs.size() + free));
  setN("k_eq_model", 1.0);
  setN("k_dv", 2.0);
  setN("consonly", 0.0);
  setN("noconstant", 0.0);
  const bool converged = raw.contains("converged") && raw["converged"].is_boolean() &&
                         raw["converged"].get<bool>();
  setN("converged", converged ? 1.0 : 0.0);
  if (raw.contains("iters") && raw["iters"].is_number()) setN("ic", raw["iters"].get<double>());
  // e(rc): 0 when converged or when iterate(#) stopped the fit; 430 when ml's own
  // limit c(maxiter) did (vs-stata bank 2eb95e73, group rep78 == 5: e(rc) 430).
  setN("rc", converged || spec.iterate ? 0.0 : 430.0);
  // A null statistic (no testable slope; athrho dropped by the generalized inverse
  // of a fit that ended non-concave) is posted missing (bank 2eb95e73: e(chi2) .,
  // e(p) ., e(chi2_exog) ., e(p_exog) .).
  const auto statistic = [&](const char* key, const char* name) {
    if (!raw.contains(key)) return;
    if (raw[key].is_number()) setN(name, raw[key].get<double>());
    else if (raw[key].is_null()) setN(name, std::nan(""));
  };
  statistic("chi2", "chi2");
  statistic("df_chi2", "df_m");
  statistic("p_chi2", "p");
  statistic("chi2_exogeneity", "chi2_exog");
  statistic("p_exogeneity", "p_exog");

  if (!tobit) {
    setN("N_cds", num(raw, "N_cds", 0.0));
    setN("N_cdf", num(raw, "N_cdf", 0.0));
  }

  // e(ilog): the log likelihood of iterations 0.. in a 1 x 20 row.
  if (raw.contains("ilog") && raw["ilog"].is_array() && !raw["ilog"].empty() && raw["ilog"].size() <= 20) {
    eval::EvalMatrix m;
    m.rownames = {"r1"};
    m.data.assign(1, std::vector<double>(20, 0.0));
    size_t i = 0;
    for (const auto& v : raw["ilog"]) m.data[0][i++] = v.is_number() ? v.get<double>() : 0.0;
    for (int c = 1; c <= 20; ++c) m.colnames.push_back("c" + std::to_string(c));
    putM("ilog", std::move(m));
  }
  if (raw.contains("gradient") && raw["gradient"].is_array() && raw["gradient"].size() == k) {
    eval::EvalMatrix m;
    m.rownames = {"r1"};
    m.colnames = cols;
    m.data.assign(1, {});
    for (const auto& v : raw["gradient"]) m.data[0].push_back(v.is_number() ? v.get<double>() : 0.0);
    putM("gradient", std::move(m));
  }
  if (robustLike && raw.contains("e_Vmb") && raw["e_Vmb"].is_object()) {
    const ojson& vm = raw["e_Vmb"].value("matrix", ojson::array());
    if (vm.is_array() && vm.size() == k) {
      eval::EvalMatrix m;
      m.rownames = cols;
      m.colnames = cols;
      m.data.assign(k, std::vector<double>(k, 0.0));
      for (size_t a = 0; a < k; ++a) {
        if (!vm[a].is_array() || vm[a].size() != k) return;
        for (size_t c = 0; c < k; ++c) m.data[a][c] = vm[a][c].is_number() ? vm[a][c].get<double>() : 0.0;
      }
      putM("V_modelbased", std::move(m));
    }
  }
}

}  // namespace piet::handlers::ivml_detail
