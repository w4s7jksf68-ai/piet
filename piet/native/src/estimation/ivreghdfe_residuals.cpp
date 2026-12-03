// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreghdfe's residuals() / residuals2 option (ivreghdfe 4.1.11 with absorb()): the IV
// fit runs on the data with the absorbed effects partialled out, and the option saves
// that fit's residuals, u = y~ - X~ b, as a double variable labelled "Residuals",
// missing outside e(sample), and names it in e(resid). The within transform is linear,
// so u is the transform of y - X b and is computed that way here.
#include "ivreghdfe_residuals.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

#include "estimation_internal.h"
#include "statistics_command_support.h"
#include "piet/eval/errors.h"
#include "piet/handlers/observations.h"  // runDrop
#include "piet/mutation_result.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;

namespace {

std::string lowerAscii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool plainName(const std::string& s) {
  if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
  for (char c : s)
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
  return true;
}

ojson refusal(const std::string& msg, int rc) {
  return ojson(eval::errorBlock("engine_error", msg, std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

ojson unsupported(const std::string& why) {
  return ojson(eval::errorBlock(
      "unsupported_option",
      "ivreghdfe's residuals() is a valid option that this version of PIET does not compute " + why +
          ".",
      std::nullopt, std::nullopt, std::nullopt, std::nullopt));
}

}  // namespace

bool ivreghdfeLevels(SessionState& session, const std::vector<int64_t>& rows,
                     const std::vector<std::string>& fe, const std::vector<double>& w,
                     IvreghdfeLevels& out, std::string* bad) {
  const size_t N = rows.size();
  out = IvreghdfeLevels();
  out.w = w.empty() ? std::vector<double>(N, 1.0) : w;
  if (out.w.size() != N) return false;
  Datastore* ds = session.datastore();
  for (const auto& f : fe) {
    // a numeric variable by its values, a string one by its level codes; an interaction
    // `a#b` by the combination of its parts' keys (levels ordered by a, then b)
    std::vector<std::vector<double>> key(N);
    size_t start = 0;
    while (true) {
      const size_t h = f.find('#', start);
      const std::string part = f.substr(start, h == std::string::npos ? std::string::npos : h - start);
      if (const double* fc = est_detail::f64ColumnM4(session, part)) {
        for (size_t i = 0; i < N; ++i) key[i].push_back(fc[rows[i]]);
      } else {
        const cecon::Column* sc = nullptr;
        try {
          if (ds != nullptr && ds->has(part) && ds->col(part).dtype == cecon::DType::Factor)
            sc = &ds->col(part);
        } catch (const std::exception&) {
          sc = nullptr;
        }
        if (sc == nullptr) {
          if (bad != nullptr) *bad = part;
          return false;
        }
        for (size_t i = 0; i < N; ++i) key[i].push_back(static_cast<double>(sc->codes()[rows[i]]));
      }
      if (h == std::string::npos) break;
      start = h + 1;
    }
    std::map<std::vector<double>, int32_t> level;
    for (size_t i = 0; i < N; ++i) level.emplace(key[i], 0);
    int32_t nl = 0;
    for (auto& kv : level) kv.second = nl++;
    out.codes.emplace_back(N);
    out.mass.emplace_back(static_cast<size_t>(nl), 0.0);
    for (size_t i = 0; i < N; ++i) {
      const int32_t c = level.find(key[i])->second;
      out.codes.back()[i] = c;
      out.mass.back()[static_cast<size_t>(c)] += out.w[i];
    }
  }
  return true;
}

bool ivreghdfeWithin(const IvreghdfeLevels& lv, std::vector<double>& v) {
  const auto& codes = lv.codes;
  const auto& mass = lv.mass;
  const auto& w = lv.w;
  const size_t F = codes.size(), N = v.size();
  if (F == 0) return true;
  if (codes[0].size() != N) return false;
  // weighted level sums of a row vector, per factor
  auto levelSums = [&](const std::vector<double>& r, std::vector<std::vector<double>>& s) {
    for (size_t f = 0; f < F; ++f) {
      s[f].assign(mass[f].size(), 0.0);
      for (size_t i = 0; i < N; ++i) s[f][static_cast<size_t>(codes[f][i])] += w[i] * r[i];
    }
  };
  auto expand = [&](const std::vector<std::vector<double>>& a, std::vector<double>& r) {
    r.assign(N, 0.0);
    for (size_t f = 0; f < F; ++f)
      for (size_t i = 0; i < N; ++i) r[i] += a[f][static_cast<size_t>(codes[f][i])];
  };
  auto meanMax = [&](const std::vector<std::vector<double>>& s) {
    double m = 0;
    for (size_t f = 0; f < F; ++f)
      for (size_t l = 0; l < s[f].size(); ++l)
        if (mass[f][l] > 0) m = std::max(m, std::fabs(s[f][l] / mass[f][l]));
    return m;
  };
  double scale = 0;
  for (double x : v) scale = std::max(scale, std::fabs(x));
  if (F == 1) {
    std::vector<std::vector<double>> s(1);
    levelSums(v, s);
    for (size_t i = 0; i < N; ++i) {
      const auto c = static_cast<size_t>(codes[0][i]);
      if (mass[0][c] > 0) v[i] -= s[0][c] / mass[0][c];
    }
  } else if (scale > 0) {
    // M_D v = v - D a with (D'WD) a = D'W v, by conjugate gradients preconditioned
    // with the levels' weights
    std::vector<std::vector<double>> a(F), r(F), z(F), p(F), q(F);
    for (size_t f = 0; f < F; ++f) a[f].assign(mass[f].size(), 0.0);
    levelSums(v, r);
    double rz = 0;
    for (size_t f = 0; f < F; ++f) {
      z[f].resize(r[f].size());
      for (size_t l = 0; l < r[f].size(); ++l) {
        z[f][l] = mass[f][l] > 0 ? r[f][l] / mass[f][l] : 0.0;
        rz += r[f][l] * z[f][l];
      }
      p[f] = z[f];
    }
    std::vector<double> dp;
    for (int it = 0; it < 100000 && meanMax(r) > 1e-14 * scale && rz > 0; ++it) {
      expand(p, dp);
      levelSums(dp, q);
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
          z[f][l] = mass[f][l] > 0 ? r[f][l] / mass[f][l] : 0.0;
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
  }
  if (scale > 0) {
    // the transformed vector is orthogonal to every level: checked on the result itself
    std::vector<std::vector<double>> chk(F);
    levelSums(v, chk);
    if (meanMax(chk) > 1e-10 * scale) return false;
  }
  return true;
}

bool isIvreghdfeResidKey(const std::string& key) {
  const std::string k = lowerAscii(key);
  if (k == "residuals2") return true;
  return k.size() >= 3 && k.size() <= 9 && std::string("residuals").compare(0, k.size(), k) == 0;
}

std::optional<ojson> parseIvreghdfeResidOption(
    const std::vector<std::pair<std::string, eval::OptValue>>& opts, IvreghdfeResidRequest& out) {
  for (const auto& [k, v] : opts) {
    if (!isIvreghdfeResidKey(k)) continue;
    if (v.isBool || lowerAscii(k) == "residuals2") {
      if (!v.isBool) return refusal("option residuals2() not allowed", 198);
      out.name = "_reghdfe_resid";
      out.replace = true;
      continue;
    }
    std::string nm = v.strValue;
    nm.erase(0, nm.find_first_not_of(" \t"));
    nm.erase(nm.find_last_not_of(" \t") + 1);
    if (!plainName(nm) || nm.size() > 32) return refusal(nm.empty() ? "invalid name" : nm + " invalid name", 198);
    out.name = nm;
    out.replace = false;
  }
  return std::nullopt;
}

std::optional<ojson> checkIvreghdfeResidRequest(SessionState& session,
                                                const IvreghdfeResidRequest& req,
                                                const std::vector<std::string>& terms,
                                                const std::vector<std::string>& fe) {
  if (req.name.empty()) return std::nullopt;
  Datastore* ds = session.datastore();
  if (ds == nullptr) return unsupported("without data in memory");
  // residuals(name) asks for a new variable (ivreghdfe: confirm new variable)
  if (!req.replace && ds->has(req.name)) return refusal("variable " + req.name + " already defined", 110);
  for (const auto& t : terms)
    if (!plainName(t) || !ds->has(t) || ds->dtype(t) != "f64")
      return unsupported("for the term `" + t + "` (only plain numeric variables are computed)");
  // the absorbed grouping variables: numeric or string (ivreghdfeLevels reads both)
  for (const auto& f : fe)
    if (!plainName(f) || !ds->has(f) || (ds->dtype(f) != "f64" && ds->dtype(f) != "factor"))
      return unsupported("for the absorbed term `" + f + "` (only plain numeric variables are computed)");
  return std::nullopt;
}

std::optional<ojson> saveIvreghdfeResiduals(SessionState& session, const IvreghdfeResidRequest& req,
                                            const std::string& depvar,
                                            const std::vector<std::string>& fe,
                                            const std::string& weightVar) {
  if (req.name.empty()) return std::nullopt;
  if (!session.lastModel().has_value()) return unsupported("without the fit's e()");
  const LastModel& lm = *session.lastModel();
  const auto rows = est_detail::esampleRowsM4(session, lm);
  const auto ebA = session.eval.resolveEMatrixFor("b", eval::EvalSession::EReader::kCopy);
  if (!rows.has_value() || rows->empty() || !ebA.matrix.has_value() || ebA.matrix->data.size() != 1)
    return unsupported("without the fit's e(sample) and e(b)");
  const eval::EvalMatrix& eb = *ebA.matrix;
  const double* yc = est_detail::f64ColumnM4(session, depvar);
  if (yc == nullptr) return unsupported("for the dependent variable `" + depvar + "`");
  // X b: every coefficient of a variable (an omitted one, `o.x`, is zero)
  std::vector<std::pair<const double*, double>> xb;
  for (size_t j = 0; j < eb.colnames.size(); ++j) {
    const std::string& c = eb.colnames[j];
    if (c == "_cons") return unsupported("for a fit that kept a constant");
    if (c.rfind("o.", 0) == 0) continue;
    const double* xc = est_detail::f64ColumnM4(session, c);
    if (xc == nullptr) return unsupported("for the coefficient `" + c + "`");
    xb.emplace_back(xc, eb.data[0][j]);
  }
  const double* wc = weightVar.empty() ? nullptr : est_detail::f64ColumnM4(session, weightVar);
  if (!weightVar.empty() && wc == nullptr) return unsupported("for the weight `" + weightVar + "`");
  const size_t N = rows->size();
  std::vector<double> v(N), w(N, 1.0);
  for (size_t i = 0; i < N; ++i) {
    const int64_t r = (*rows)[i];
    double s = yc[r];
    for (const auto& [xc, b] : xb) s -= b * xc[r];
    v[i] = s;
    if (wc != nullptr) w[i] = wc[r];
  }
  // the absorbed factors over e(sample)
  IvreghdfeLevels lv;
  std::string bad;
  if (!ivreghdfeLevels(session, *rows, fe, w, lv, &bad))
    return unsupported("for the absorbed term `" + bad + "`");
  if (!ivreghdfeWithin(lv, v)) return unsupported("here: the within transform did not converge");
  Datastore* ds = session.datastore();
  if (ds == nullptr) return unsupported("without data in memory");
  std::vector<double> vals(static_cast<size_t>(ds->nRows()), std::numeric_limits<double>::quiet_NaN());
  for (size_t i = 0; i < N; ++i) vals[static_cast<size_t>((*rows)[i])] = v[i];
  if (req.replace && ds->has(req.name)) {
    const ojson d = runDrop({req.name}, session);
    if (d.is_object() && d.value("type", std::string()) == "error") return d;
  }
  ojson err;
  if (!statcmd_detail::estimWriteColumn(session, req.name, vals, &err, "double")) return err;
  session.invalidateDatastore();
  session.varMeta[req.name].stataType = "double";
  session.varMeta[req.name].label = "Residuals";
  session.syncEvalVarLabels();
  session.eval.setEString("resid", req.name);
  session.noteEOnFit("resid");
  return std::nullopt;
}

ojson ivreghdfeResidMutation(SessionState& session, const std::string& name, bool replaced) {
  std::vector<std::string> added, rewritten;
  (replaced ? rewritten : added).push_back(name);
  return mutationResult(session, "gen", added, {}, rewritten);
}

}  // namespace piet::handlers
