// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreghdfe (4.1.11) on ivreg2's fit computed in PIET (see ivreghdfe_native.h).
//
// ivreghdfe runs its own copy of ivreg2. With absorb() it sets small and noconstant,
// sweeps duplicates and collinear terms on the data as typed, then partials the
// absorbed effects out of every variable of the model (weighted by the fit's weights)
// and hands the result to ivreg2's estimators with the count of absorbed coefficients
// (HDFE df_a, or 1 when every absorbed effect is nested in a cluster variable) added
// to the small-sample adjustment sdofminus and posted as e(partialcons). That part is
// ivreg2_native.cpp's (Ivreg2NativeIn::absorb). Here: the bookkeeping reghdfe posts
// about the absorbed variables, and ivreghdfe's labels over ivreg2's.
#include "ivreghdfe_native.h"

#include <cmath>
#include <set>
#include <sstream>

namespace piet::handlers {
using ojson = nlohmann::ordered_json;

bool ivreghdfeDofTable(const ojson& raw, const std::vector<std::string>& fe,
                       std::vector<std::vector<double>>& rows) {
  rows.clear();
  if (fe.empty() || fe.size() > 2 || !raw.is_object() || !raw.contains("absorbed") ||
      !raw["absorbed"].is_object())
    return false;
  std::set<std::string> nestedSet;
  if (raw.contains("nested_fe") && raw["nested_fe"].is_array())
    for (const auto& n : raw["nested_fe"])
      if (n.is_string()) nestedSet.insert(n.get<std::string>());
  bool anyNested = false;
  for (const auto& f : fe) {
    if (!raw["absorbed"].contains(f) || !raw["absorbed"][f].is_number()) return false;
    anyNested = anyNested || nestedSet.count(f) > 0;
  }
  size_t rest = 0;
  for (const auto& f : fe) {
    const double K = raw["absorbed"][f].get<double>();
    const bool nst = nestedSet.count(f) > 0;
    const double M = nst ? K : ((rest > 0 || anyNested) ? 1.0 : 0.0);
    if (!nst) ++rest;
    rows.push_back({K, M, K - M, 0.0, nst ? 1.0 : 0.0});
  }
  if (fe.size() == 2 && !anyNested) {
    if (!raw.contains("k_absorbed") || !raw["k_absorbed"].is_number()) return false;
    const double comps = rows[0][0] + rows[1][0] - raw["k_absorbed"].get<double>();
    rows[1][1] = comps;
    rows[1][2] = rows[1][0] - comps;
  }
  return true;
}

double ivreghdfeAbsorbCount(const std::vector<std::vector<double>>& rows) {
  double dfa = 0;
  for (const auto& r : rows) dfa += r[2];
  return dfa > 0 ? dfa : 1.0;
}

void postIvreghdfeAbsorbed(SessionState& session, const std::vector<std::string>& fe,
                           const std::vector<std::vector<double>>& rows) {
  std::vector<std::string> extended;
  for (const auto& f : fe) extended.push_back("1." + f);  // reghdfe's row name (bank 906be622 `1.rep78`)
  postIvreghdfeAbsorbedNamed(session, fe, extended, rows, {"pairwise", "clusters", "continuous"});
}

void postIvreghdfeAbsorbedNamed(SessionState& session, const std::vector<std::string>& fe,
                                const std::vector<std::string>& extended,
                                const std::vector<std::vector<double>>& rows,
                                const std::vector<std::string>& dofmethod) {
  auto put = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  auto putS = [&session](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  double initial = 0, redundant = 0, nested = 0;
  eval::EvalMatrix dt;
  for (size_t g = 0; g < fe.size() && g < rows.size(); ++g) {
    const auto& r = rows[g];
    initial += r[0];
    redundant += r[1];
    if (r[4] != 0) nested += r[0];
    dt.rownames.push_back(g < extended.size() ? extended[g] : "1." + fe[g]);
    dt.data.push_back(r);
  }
  dt.colnames = {"Categories", "Redundant", "Num Coefs", "Inexact?", "Nested?"};
  put("df_a", initial - redundant);
  put("df_a_initial", initial);
  put("df_a_redundant", redundant);
  put("df_a_nested", nested);
  put("N_hdfe", static_cast<double>(fe.size()));
  put("N_hdfe_extended", static_cast<double>(fe.size()));
  {
    auto& em = session.eval.eMatrices;
    bool done = false;
    for (auto& kv : em)
      if (kv.first == "dof_table") {
        kv.second = dt;
        done = true;
      }
    if (!done) em.emplace_back("dof_table", std::move(dt));
    session.noteEOnFit("dof_table");
  }
  std::string fes, ext, dm;
  for (const auto& f : fe) fes += (fes.empty() ? "" : " ") + f;
  for (size_t g = 0; g < fe.size(); ++g) {
    std::string x = g < extended.size() ? extended[g] : fe[g];
    // e(extended_absvars) is the row names with every `1.` taken out
    for (size_t h = x.find("1."); h != std::string::npos; h = x.find("1.", h)) x.erase(h, 2);
    ext += (ext.empty() ? "" : " ") + x;
  }
  for (const auto& d : dofmethod) dm += (dm.empty() ? "" : " ") + d;
  putS("absvars", fes);
  putS("extended_absvars", ext);
  putS("title2", "Absorbing " + std::to_string(fe.size()) + " HDFE group" + (fe.size() == 1 ? "" : "s"));
  // an empty e(dofmethod) (dofadjustments(none)) is not posted, as an empty macro is not
  if (dm.empty()) session.eval.eStrings.erase("dofmethod");
  else putS("dofmethod", dm);
}

ojson ivreghdfeAbsorbedTable(const std::vector<std::string>& fe,
                             const std::vector<std::vector<double>>& rows) {
  ojson t;
  ojson rs = ojson::array();
  bool anyNested = false, anyInexact = false;
  for (size_t g = 0; g < fe.size() && g < rows.size(); ++g) {
    const auto& r = rows[g];
    const bool nst = r[4] != 0, inexact = r[3] != 0;
    anyNested = anyNested || nst;
    anyInexact = anyInexact || inexact;
    rs.push_back({{"name", fe[g]},
                  {"categories", r[0]},
                  {"redundant", r[1]},
                  {"coefs", r[2]},
                  {"mark", nst ? "*" : (inexact ? "?" : "")}});
  }
  t["rows"] = rs;
  ojson notes = ojson::array();
  if (anyInexact) notes.push_back("? = number of redundant parameters may be higher");
  if (anyNested) notes.push_back("* = FE nested within cluster; treated as redundant for DoF computation");
  t["notes"] = notes;
  return t;
}

void finishIvreghdfeNative(SessionState& session, ojson& block, const IvreghdfeFinishIn& in) {
  auto put = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  auto putS = [&session](const std::string& nm, const std::string& v) {
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  putS("cmd", "ivreghdfe");
  putS("ivreg2cmd", "ivreghdfe");
  putS("version", "04.1.11");
  // ivreghdfe names reghdfe's predict program, reghdfe_p once the absorbed bookkeeping
  // is posted (e(N_hdfe))
  putS("predict", in.absorb ? "reghdfe_p" : "reghdfe");
  // ivreghdfe allows margins after partialling out (ivreg2 does not): with endogenous
  // regressors as ivregress posts it, else as regress does
  const double* endogCt = session.eval.eScalars.find("endog_ct");
  if (endogCt != nullptr && *endogCt > 0) {
    putS("marginsnotok", "Residuals SCores");
  } else {
    session.eval.eStrings.erase("marginsnotok");
  }
  putS("marginsok", "XB default");
  if (!in.clustvar.empty() && !session.eval.eStrings.get("clustvar", std::string()).empty())
    putS("clustvar", in.clustvar);
  if (in.absorb) {
    if (in.absvars.empty()) {
      postIvreghdfeAbsorbed(session, in.fe, in.dof);
    } else {
      postIvreghdfeAbsorbedNamed(session, in.absvars, in.extended, in.dof, in.dofmethod);
    }
    // e(N_full): e(N) (the sum of the weights under fweight) and the singletons dropped
    // (bank 47d85906 `[fweight=w], absorb(rep78)`: N_full 142 = e(N))
    const double* eN = session.eval.eScalars.find("N");
    put("N_full", eN != nullptr ? *eN + in.singletons : in.nFull);
    put("num_singletons", in.singletons);
    put("drop_singletons", in.keepSingletons ? 0.0 : 1.0);
    if (block.is_object() && block.contains("ivreg2") && block["ivreg2"].is_object()) {
      // the table names each term as e(extended_absvars) does (`a#b`)
      std::vector<std::string> shown = in.fe;
      for (size_t g = 0; g < in.extended.size() && g < shown.size(); ++g) {
        std::string x = in.extended[g];
        for (size_t h = x.find("1."); h != std::string::npos; h = x.find("1.", h)) x.erase(h, 2);
        shown[g] = x;
      }
      ojson t = ivreghdfeAbsorbedTable(shown, in.dof);
      // reghdfe's note "(MWFE estimator converged in # iterations)": one absorbed
      // variable is partialled out exactly, in one iteration (bank c72095db, 6e1240e2).
      // With several the count is that of reghdfe's accelerated iterations, which are
      // not the within transform computed here: no count is shown then.
      if (in.fe.size() == 1) t["iterations"] = 1;
      block["ivreg2"]["absorbed"] = t;
      // reghdfe warns that singletons are kept, as it reads keepsingletons
      if (in.singletonWarning) block["ivreg2"]["singleton_warning"] = true;
    }
  }
  if (block.is_object()) {
    // ivreghdfe ends on its coefficient table's settings (bank 1cc14749: r(mcmethod)),
    // after the listing of the stored first stages under `first` (their names)
    ojson ra;
    ra["scalars"] = ojson::object();
    ra["macros"] = {{"mcmethod", "noadjust"}};
    if (block.contains("r_after_fit") && block["r_after_fit"].is_object() &&
        block["r_after_fit"].contains("macros") && block["r_after_fit"]["macros"].is_object() &&
        block["r_after_fit"]["macros"].contains("names"))
      ra["macros"]["names"] = block["r_after_fit"]["macros"]["names"];
    // a coefficient fixed at zero with no variance -- a regressor the absorbed effects
    // annihilate, kept in e(b) under its own name -- is noted "(omitted)" by the table
    // (bank 073412864 `(x=spirits), absorb(sid)` with x = sid: r(label1))
    {
      const auto ebA = session.eval.resolveEMatrixFor("b", eval::EvalSession::EReader::kCopy);
      const auto eVA = session.eval.resolveEMatrixFor("V", eval::EvalSession::EReader::kCopy);
      if (ebA.matrix.has_value() && eVA.matrix.has_value() && ebA.matrix->data.size() == 1 &&
          eVA.matrix->data.size() == ebA.matrix->data[0].size()) {
        const auto& eb = *ebA.matrix;
        const auto& eV = *eVA.matrix;
        for (size_t j = 0; j < eb.colnames.size() && j < eb.data[0].size(); ++j) {
          const std::string& nm = eb.colnames[j];
          const bool marked = nm.find("o.") != std::string::npos || nm.find("b.") != std::string::npos;
          if (!marked && eb.data[0][j] == 0.0 && eV.data[j][j] == 0.0)
            ra["macros"]["label" + std::to_string(j + 1)] = "(omitted)";
        }
      }
    }
    // `first` lists the first stages it stored as _ivreg2_<endogenous regressor> (bank
    // 3f9aa948 `absorb(rep78) first`: r(names) _ivreg2_mpg)
    if (in.first) {
      std::string names, e;
      std::istringstream endog(session.eval.eStrings.get("instd1", std::string()));
      while (endog >> e) names += (names.empty() ? "" : " ") + ("_ivreg2_" + e);
      if (!names.empty()) ra["macros"]["names"] = names;
    }
    block["r_after_fit"] = ra;
    block["estimator"] = "ivreghdfe";
  }
  if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object() && block.is_object()) {
    for (const char* k : {"r_after_fit", "estimator", "ivreg2"})
      if (block.contains(k)) (*session.lastEstBlock)[k] = block[k];
  }
}

}  // namespace piet::handlers
