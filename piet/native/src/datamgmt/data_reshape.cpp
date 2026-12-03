// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// data reshape.
#include "data_combine_internal.h"
#include "piet/handlers/data_combine.h"
#include "piet/handlers/observations.h"
#include "piet/handlers/descriptive.h"  // postDescribeResults (reshape.ado Report1)
#include "piet/handlers/variables.h"    // resolveByKeyNames: `reshape i` / `reshape xi` names
#include "piet/display_hardening.h"     // fmtStataDefaultG: reshape error's j values
#include "data/reshape_suffix.h"        // reshape long: real() of a name's j text
#include "piet/cclass.h"                // settingCValue: c(reshape_favor)

#include <set>
namespace piet::handlers::data_mutation_detail {
const piet::eval::OptVocab& kVocabReshape = piet::eval::registerOptVocab(
    {"reshape"}, {{"i", "j"},
     {}});
}
namespace piet::handlers::data_combine_detail {
// Two registrations for `reshape` (one per detail namespace, above and below)
// both sit in this file. Registering the same token twice UNIONS the sets into
// one registry slot (documented, deliberate — errors.h), and a set unioned with
// itself is itself, so the single-registry law (BUG-233) holds with both here.
// reshape.ado's syntax line: I() J() ATwl() String favor(); `string` is read
// by runReshape (s/str/string, and j(t, string)), atwl() too (at/atw/atwl).
const piet::eval::OptVocab& kVocabReshape = piet::eval::registerOptVocab(
    {"reshape"}, {{"i", "j", "string", "favor", "atwl"},
     {}});


// _parse_ivar_jvar: opts["i"]/["j"] are space-separated token strings
// (tokenizer stores paren-option values as raw text: `i(id year)` ->
// {"i": "id year"}).
std::pair<std::vector<std::string>, std::optional<std::string>> parseIvarJvar(
    const std::vector<std::pair<std::string, eval::OptValue>>& opts) {
  std::optional<std::string> iRaw, jRaw;
  bool iIsBool = false, jIsBool = false;
  for (const auto& [k, v] : opts) {
    if (k == "i") {
      if (v.isBool) iIsBool = true;
      else iRaw = v.strValue;
    }
    if (k == "j") {
      if (v.isBool) jIsBool = true;
      else jRaw = v.strValue;
    }
  }
  if (iIsBool || !iRaw.has_value() || iRaw->empty()) return {{}, std::nullopt};
  std::vector<std::string> iVars;
  {
    std::istringstream iss(*iRaw);
    std::string tok;
    while (iss >> tok) iVars.push_back(tok);
  }
  if (jIsBool || !jRaw.has_value() || jRaw->empty()) return {iVars, std::nullopt};
  std::istringstream jss(*jRaw);
  std::string jVar;
  jss >> jVar;
  return {iVars, jVar};
}
}
namespace piet::handlers {
using namespace data_combine_detail;

// ---------------------------------------------------------------------------
// reshape's remembered settings and its non-reshaping subcommands
// ---------------------------------------------------------------------------
// Stata keeps reshape's definitions in _dta characteristics: ReS_i (i), ReS_j
// (j), ReS_jv (j values given to `reshape j`), ReS_str (string j), ReS_Xij (the
// stubs, `@` included), ReS_atwl (atwl()), Res_Xi (`reshape xi`) and ReS_ver.
// `reshape i|j|xij|xi` set them one at a time, `reshape long|wide` with no
// stubs reshapes by them, `reshape` / `reshape query` reports them and
// `reshape error` lists the observations that stop a reshape.
namespace {

std::string reshapeChar(const SessionState& s, const std::string& name) {
  for (const auto& c : s.characteristics)
    if (c.varname == "_dta" && c.charname == name) return c.value;
  return std::string();
}

// An empty value deletes the characteristic, as `char _dta[x] ""` does.
void setReshapeChar(SessionState& s, const std::string& name, const std::string& value) {
  auto& cs = s.characteristics;
  cs.erase(std::remove_if(cs.begin(), cs.end(),
                          [&](const DtaCharacteristic& c) {
                            return c.varname == "_dta" && c.charname == name;
                          }),
           cs.end());
  if (!value.empty()) cs.push_back({"_dta", name, value});
}

std::vector<std::string> reshapeWords(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream in(s);
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}

std::string reshapeJoin(const std::vector<std::string>& v) {
  std::string out;
  for (const auto& w : v) out += (out.empty() ? "" : " ") + w;
  return out;
}

// The name a stub gives for one j text: `@` replaced by it, or it appended.
std::string reshapeSubname(const std::string& stub, const std::string& sub) {
  const size_t at = stub.find('@');
  if (at == std::string::npos) return stub + sub;
  return stub.substr(0, at) + sub + stub.substr(at + 1);
}

// reshape's syntax picture, as Stata's log prints it.
const char* const kReshapePicture =
    "         long                                wide\n"
    "        +---------------+                   +------------------+\n"
    "        | i   j   a   b |                   | i   a1 a2  b1 b2 |\n"
    "        |---------------| <--- reshape ---> |------------------|\n"
    "        | 1   1   1   2 |                   | 1   1   3   2  4 |\n"
    "        | 1   2   3   4 |                   | 2   5   7   6  8 |\n"
    "        | 2   1   5   6 |                   +------------------+\n"
    "        | 2   2   7   8 |\n"
    "        +---------------+\n"
    "\n"
    "        long to wide: reshape wide a b, i(i) j(j)    (j existing variable)\n"
    "        wide to long: reshape long a b, i(i) j(j)    (j new variable)\n";

bool reshapeHasInfo(const SessionState& s) {
  for (const char* k : {"ReS_i", "ReS_j", "ReS_jv", "ReS_Xij", "Res_Xi", "ReS_atwl", "ReS_str"})
    if (!reshapeChar(s, k).empty()) return true;
  return false;
}

bool reshapeVarExists(SessionState& s, const std::string& name) {
  if (name.empty() || !s.hasData()) return false;
  Datastore* ds = s.datastore();
  return ds != nullptr && ds->has(name);
}

ojson reshapeDisplay(const std::string& text) {
  ojson b;
  b["type"] = "display";
  b["text"] = text;
  return b;
}

// `reshape` / `reshape query`: the definitions in a box, then what to type next.
std::string reshapeQueryText(SessionState& s) {
  std::string cons = reshapeChar(s, "ReS_i"), grpvar = reshapeChar(s, "ReS_j"),
              values = reshapeChar(s, "ReS_jv"), vars = reshapeChar(s, "ReS_Xij"),
              car = reshapeChar(s, "Res_Xi"), atwl = reshapeChar(s, "ReS_atwl"),
              isstr = reshapeChar(s, "ReS_str");
  const bool hasinfo = reshapeHasInfo(s);
  std::ostringstream o;
  if (!grpvar.empty())
    o << (reshapeVarExists(s, grpvar) ? "(data are long)\n" : "(data are wide)\n");
  else
    o << "(data have not been reshaped yet)\n";
  o << "\n";
  if (!hasinfo) {
    o << "    Syntax reminder:\n" << kReshapePicture << "\n"
      << "    See help reshape for more information.\n";
    return o.str();
  }
  const std::string consShown = cons.empty() ? "<varlist>" : cons;
  std::string grpShown = grpvar, valShown = values;
  if (grpvar.empty()) {
    grpShown = "<varname>";
    if (values.empty()) valShown = "[<#> - <#>]";
  } else if (isstr == "1") {
    valShown = values + ", string";
  }
  std::string varsShown = vars;
  if (vars.empty())
    varsShown = "<varnames-without-#j-suffix>";
  else if (!atwl.empty())
    varsShown = vars + ", atwl(" + atwl + ")";
  const std::string carShown = car.empty() ? "<varlist>" : car;

  auto pad = [](std::string t, size_t col) {  // continue at 1-based column `col`
    if (t.size() < col - 1) t.append(col - 1 - t.size(), ' ');
    return t;
  };
  // Qlist: the words from column `col`, wrapped inside the right-hand cell.
  auto qlist = [&](std::string line, size_t col, const std::string& words) {
    for (const auto& w : reshapeWords(words)) {
      if (col + w.size() + 1 >= 79) {
        o << line << std::string(79 - col, ' ') << "|\n";
        line = pad("|", 32) + "| ";
        col = 34;
      }
      line += w + " ";
      col += w.size() + 1;
    }
    o << line << std::string(col < 79 ? 79 - col : 0, ' ') << "|\n";
  };
  const std::string rule = "+" + std::string(77, '-') + "+\n";
  o << rule;
  o << pad("| Xij", 32) << pad("| Command/contents", 47) << "|\n";
  o << "|" << std::string(30, '-') << "+" << std::string(46, '-') << "|\n";
  o << pad(pad("| Subscript i,j definitions:", 32) + "|", 79) << "|\n";
  qlist(pad("|  group id variable(s)", 32) + "| reshape i ", 44, consShown);
  qlist(pad("|  within-group variable", 32) + "| reshape j ", 44, grpShown + " " + valShown);
  o << pad(pad("|   and its range", 32) + "|", 79) << "|\n";
  o << pad(pad("|", 32) + "|", 79) << "|\n";
  o << pad(pad("| Variable X definitions:", 32) + "|", 79) << "|\n";
  qlist(pad("|  varying within group", 32) + "| reshape xij ", 46, varsShown);
  qlist("|  constant within group (opt) | reshape xi  ", 46, carShown);
  o << rule;
  if (cons.empty()) {
    o << "First type reshape i to define the i variable.\n";
    return o.str();
  }
  if (grpvar.empty()) {
    o << "Type reshape j to define the j variable and, optionally, values.\n";
    return o.str();
  }
  if (vars.empty()) {
    o << "Type reshape xij to define variables that vary within i.\n";
    return o.str();
  }
  if (car.empty()) o << "Optionally type reshape xi to define variables that are constant within i.\n";
  if (!reshapeVarExists(s, grpvar)) {
    o << "Type reshape long to convert the data to long form.\n";
    return o.str();
  }
  o << "Type reshape wide to convert the data to wide form.\n";
  return o.str();
}

// One cell of the data as a comparable key (a number's bits, or a string's text).
struct ReshapeCells {
  const Datastore* ds = nullptr;
  std::string key(const std::string& var, int64_t r) const {
    const cecon::Column& c = ds->col(var);
    if (c.dtype == cecon::DType::Factor) {
      const int32_t code = c.codes()[r];
      return code < 0 || static_cast<size_t>(code) >= c.levels.size()
                 ? std::string("s:")
                 : "s:" + c.levels[static_cast<size_t>(code)];
    }
    double x = c.f64()[r];
    if (x == 0.0) x = 0.0;
    std::ostringstream o;
    o.precision(17);
    o << "n:" << x;
    return o.str();
  }
  std::string text(const std::string& var, int64_t r) const {
    const cecon::Column& c = ds->col(var);
    if (c.dtype == cecon::DType::Factor) {
      const int32_t code = c.codes()[r];
      return code < 0 || static_cast<size_t>(code) >= c.levels.size()
                 ? std::string()
                 : c.levels[static_cast<size_t>(code)];
    }
    const double x = c.f64()[r];
    return std::isnan(x) ? std::string(".") : piet::fmtStataDefaultG(x);
  }
  bool isString(const std::string& var) const {
    return ds->col(var).dtype == cecon::DType::Factor;
  }
};

// The rows of `vars` for the observations `rows`, one per line (reshape
// error's `list`).
std::string reshapeListing(const ReshapeCells& cells, const std::vector<std::string>& vars,
                           const std::vector<int64_t>& rows) {
  std::vector<size_t> w(vars.size());
  for (size_t k = 0; k < vars.size(); ++k) {
    w[k] = vars[k].size();
    for (int64_t r : rows) w[k] = std::max(w[k], cells.text(vars[k], r).size());
  }
  auto line = [&](const std::vector<std::string>& cellsText) {
    std::string out = "     |";
    for (size_t k = 0; k < cellsText.size(); ++k)
      out += " " + std::string(w[k] - cellsText[k].size(), ' ') + cellsText[k] + "  ";
    out.pop_back();
    return out + "|\n";
  };
  size_t width = 0;
  for (size_t k = 0; k < vars.size(); ++k) width += w[k] + 3;
  const std::string rule = "     +" + std::string(width - 1, '-') + "+\n";
  std::string out = rule + line(vars);
  out += "     |" + std::string(width - 1, '-') + "|\n";
  for (int64_t r : rows) {
    std::vector<std::string> t;
    for (const auto& v : vars) t.push_back(cells.text(v, r));
    out += line(t);
  }
  return out + rule;
}

void reshapePostR(SessionState& s, const std::vector<std::pair<std::string, double>>& vals) {
  eval::replaceRClass(s.eval);
  std::vector<std::string> names;
  for (const auto& [k, v] : vals) {
    s.eval.rValues.set(k, v);
    names.push_back(k);
  }
  eval::declareRPosted(s.eval, "reshape", names);
}

// `reshape error`: what stops the reshape the definitions describe. Every
// refusal inside is reported and the command still ends rc 0 (Stata runs it
// under capture noisily). It replaces r() as the commands it runs do: the
// one-way tabulate of j (r(N), r(r)) and the counts of problem observations.
ojson reshapeErrorBlocks(SessionState& s) {
  ojson blocks = ojson::array();
  std::ostringstream o;
  auto done = [&]() {
    if (!o.str().empty()) blocks.push_back(reshapeDisplay(o.str()));
    return blocks;
  };
  auto notDefd = [&](const std::string& what) {
    if (reshapeHasInfo(s)) {
      o << what << " not defined\n";
    } else {
      o << "data have not been reshaped yet\n"
        << "    What you typed is a syntax error because the data have not been reshaped\n"
        << "    previously. The basic syntax of reshape is\n\n"
        << kReshapePicture;
    }
    return done();
  };
  const std::string j = reshapeChar(s, "ReS_j");
  const bool jstr = reshapeChar(s, "ReS_str") == "1";
  const std::vector<std::string> iv = reshapeWords(reshapeChar(s, "ReS_i"));
  const std::vector<std::string> xij = reshapeWords(reshapeChar(s, "ReS_Xij"));
  const std::string atwl = reshapeChar(s, "ReS_atwl");
  std::vector<std::string> xi = reshapeWords(reshapeChar(s, "Res_Xi"));
  std::vector<std::string> jv = reshapeWords(reshapeChar(s, "ReS_jv"));
  if (j.empty()) return notDefd("reshape j");
  if (!s.hasData() || s.datastore() == nullptr) {
    o << "no variables defined\n";
    return done();
  }
  const bool islong = reshapeVarExists(s, j);
  ReshapeCells cells;
  cells.ds = s.datastore();
  if (islong) {
    const bool isStr = cells.isString(j);
    if (isStr && !jstr) {
      o << "variable " << j << " is string; specify option string\n";
      return done();
    }
    if (!isStr && jstr) {
      o << "variable " << j << " is numeric\n";
      return done();
    }
    for (int64_t r = 0; r < cells.ds->nRows(); ++r) {
      const std::string t = cells.text(j, r);
      if ((!isStr && t == ".") || (isStr && trim(t).empty())) {
        o << "variable " << j << " contains missing values\n";
        return done();
      }
      if (isStr && t != trim(t)) {
        o << "variable " << j << " has leading or trailing blanks\n";
        return done();
      }
    }
  }
  if (iv.empty()) return notDefd("reshape i");
  if (xij.empty()) return notDefd("reshape xij");

  // The j values (when not given) and the variables constant within i (when
  // not given), found as a reshape would find them.
  auto jvText = [](const std::vector<std::string>& v) {
    return "(j = " + reshapeJoin(v) + ")\n";
  };
  const std::vector<std::string> names = cells.ds->names();
  if (jv.empty() && islong) {
    if (!cells.isString(j)) {
      std::set<double> distinct;
      int64_t n = 0;
      const double* d = cells.ds->col(j).f64();
      for (int64_t r = 0; r < cells.ds->nRows(); ++r)
        if (!std::isnan(d[r])) {
          ++n;
          distinct.insert(d[r]);
        }
      for (double v : distinct) jv.push_back(piet::fmtStataDefaultG(v));
      reshapePostR(s, {{"N", static_cast<double>(n)}, {"r", static_cast<double>(distinct.size())}});
    } else {
      std::set<std::string> distinct;
      for (int64_t r = 0; r < cells.ds->nRows(); ++r) distinct.insert(cells.text(j, r));
      jv.assign(distinct.begin(), distinct.end());
    }
    o << jvText(jv);
  } else if (jv.empty()) {
    // Wide: the j texts are what the stubs' names hold where `@` stands.
    std::map<std::string, std::string> res;  // name -> its j text (a later stub wins)
    for (const auto& x : xij) {
      const size_t at = x.find('@');
      const std::string lft = at == std::string::npos ? x : x.substr(0, at);
      const std::string rgt = at == std::string::npos ? std::string() : x.substr(at + 1);
      for (const auto& nm : names)
        if (nm.size() > lft.size() + rgt.size() && nm.compare(0, lft.size(), lft) == 0 &&
            nm.compare(nm.size() - rgt.size(), rgt.size(), rgt) == 0)
          res[nm] = nm.substr(lft.size(), nm.size() - lft.size() - rgt.size());
    }
    if (res.empty()) {
      o << "no xij variables found\n"
        << "    You typed something like reshape wide a b, i(i) j(j).\n"
        << "    reshape looked for existing variables named a# and b# but could not find any.\n"
        << "    Remember this picture:\n\n"
        << kReshapePicture;
      return done();
    }
    if (!jstr) {
      std::set<double> distinct;
      int64_t n = 0;
      for (const auto& [nm, t] : res) {
        char* end = nullptr;
        const double v = std::strtod(t.c_str(), &end);
        if (t.empty() || end == nullptr || *end != '\0' || !std::isfinite(v)) continue;
        ++n;
        distinct.insert(v);
      }
      if (distinct.empty()) {
        o << "variable " << j << " contains all missing values\n";
        return done();
      }
      for (double v : distinct) jv.push_back(piet::fmtStataDefaultG(v));
      reshapePostR(s, {{"N", static_cast<double>(n)}, {"r", static_cast<double>(distinct.size())}});
    } else {
      std::set<std::string> distinct;
      for (const auto& [nm, t] : res) distinct.insert(t);
      jv.assign(distinct.begin(), distinct.end());
    }
    o << jvText(jv);
  }
  if (xi.empty()) {
    std::set<std::string> out(iv.begin(), iv.end());
    out.insert(j);
    for (const auto& x : xij) {
      if (islong) {
        out.insert(reshapeSubname(x, atwl));
      } else {
        for (const auto& v : jv) out.insert(reshapeSubname(x, v));
      }
    }
    for (const auto& nm : names)
      if (!out.count(nm)) xi.push_back(nm);
  }
  for (const auto& v : iv)
    if (!cells.ds->has(v)) {
      o << "variable " << v << " not found\n";
      return done();
    }

  // Group keys over the observations, in the order a sort by `keys` leaves.
  auto keyOf = [&](const std::vector<std::string>& vars, int64_t r) {
    std::string k;
    for (const auto& v : vars) k += cells.key(v, r) + '\x1f';
    return k;
  };
  const int64_t n = cells.ds->nRows();
  auto sortBy = [&](std::vector<std::string> keys) -> std::optional<ojson> {
    ojson sorted = runSort(keys, s);
    if (sorted.is_object() && sorted.value("type", std::string()) == "error") return sorted;
    cells.ds = s.datastore();
    return std::nullopt;
  };

  if (!islong) {
    if (auto e = sortBy(iv)) return *e;
    std::map<std::string, int64_t> cnt;
    for (int64_t r = 0; r < n; ++r) ++cnt[keyOf(iv, r)];
    std::vector<int64_t> bad;
    for (int64_t r = 0; r < n; ++r)
      if (cnt[keyOf(iv, r)] != 1) bad.push_back(r);
    const std::string id = reshapeJoin(iv);
    if (bad.empty()) {
      o << id << " is unique; there is no problem on this score\n";
      return done();
    }
    o << "\ni (" << id << ") indicates the top-level grouping such as subject id.\n"
      << "\nThe data are currently in the wide form; there should be a single\n"
      << "observation per i.\n";
    reshapePostR(s, {{"N", static_cast<double>(bad.size())}});
    o << "\n" << bad.size() << " of " << n << " observations have duplicate i values:\n"
      << reshapeListing(cells, iv, bad) << "\n(data now sorted by " << id << ")\n";
    return done();
  }

  for (const auto& v : xij)
    if (!cells.ds->has(v)) {
      o << "variable " << v << " not found\n";
      return done();
    }
  std::vector<std::string> ij = iv;
  ij.push_back(j);
  if (auto e = sortBy(ij)) return *e;
  const std::string id = reshapeJoin(iv);
  auto msg1 = [&]() {
    o << "\ni (" << id << ") indicates the top-level grouping such as subject id.\n"
      << "j (" << j << ") indicates the subgrouping such as time.\n";
  };
  {
    std::map<std::string, int64_t> cnt;
    for (int64_t r = 0; r < n; ++r) ++cnt[keyOf(ij, r)];
    std::vector<int64_t> bad;
    for (int64_t r = 0; r < n; ++r)
      if (cnt[keyOf(ij, r)] != 1) bad.push_back(r);
    if (!bad.empty()) {
      msg1();
      o << "The data are in the long form; j should be unique within i.\n\n"
        << "There are multiple observations on the same " << j << " within " << id << ".\n\n";
      reshapePostR(s, {{"N", static_cast<double>(bad.size())}});
      o << "The following " << bad.size() << " of " << n << " observations have repeated " << j
        << " values:\n"
        << reshapeListing(cells, ij, bad) << "\n(data now sorted by " << id << " " << j << ")\n";
      return done();
    }
  }
  if (xi.empty()) {
    o << j << " is unique within " << id << ";\n"
      << "there is no error with which \"reshape error\" can help.\n";
    return done();
  }
  // Is every xi variable constant within i?
  std::vector<std::string> notConst;
  {
    std::map<std::string, int64_t> firstRow;
    for (int64_t r = 0; r < n; ++r) firstRow.emplace(keyOf(iv, r), r);
    for (const auto& v : xi) {
      if (!cells.ds->has(v)) continue;
      for (int64_t r = 0; r < n; ++r)
        if (cells.key(v, r) != cells.key(v, firstRow[keyOf(iv, r)])) {
          notConst.push_back(v);
          break;
        }
    }
  }
  if (notConst.empty()) {
    std::vector<std::string> keys = iv;
    keys.insert(keys.end(), xi.begin(), xi.end());
    keys.push_back(j);
    if (auto e = sortBy(keys)) return *e;
    o << j << " is unique within " << id << " and\n"
      << "all the \"reshape xi\" variables are constant within " << j << ";\n"
      << "there is no error with which \"reshape error\" can help.\n";
    return done();
  }
  msg1();
  o << (xij.size() == 1 ? "xij variable is " : "xij variables are ") << reshapeJoin(xij) << ".\n"
    << "Thus, the following variable(s) should be constant within i:\n"
    << "      " << reshapeJoin(xi) << "\n";
  for (const auto& v : notConst) {
    // the i groups in which v varies, and their observations
    std::map<std::string, int64_t> firstRow;
    std::set<std::string> badGroups;
    for (int64_t r = 0; r < n; ++r) {
      const std::string g = keyOf(iv, r);
      auto it = firstRow.emplace(g, r).first;
      if (cells.key(v, r) != cells.key(v, it->second)) badGroups.insert(g);
    }
    std::vector<int64_t> rows;
    for (int64_t r = 0; r < n; ++r)
      if (badGroups.count(keyOf(iv, r))) rows.push_back(r);
    reshapePostR(s, {{"N", static_cast<double>(badGroups.size())}});
    std::vector<std::string> shown = ij;
    shown.push_back(v);
    o << "\n" << v << " not constant within i (" << id << ") for " << badGroups.size()
      << (badGroups.size() == 1 ? " value of i:\n" : " values of i:\n")
      << reshapeListing(cells, shown, rows);
  }
  o << "\n(data now sorted by " << id << " " << j << ")\n";
  return done();
}

ojson reshapeImpl(const std::vector<std::string>& stubsIn,
                  const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                  SessionState& session, const std::string* definedAtwl);

// The j values of `reshape j var values [, string]` (and of the one-line form's
// `j(var values)`, which reshape hands to `reshape j`): integers and `#-#`
// ranges, or words when `string` is given (a word that is no integer without
// `string` is r(198)). `str` comes in as the option and goes out true when the
// values are text. Returns Stata's refusal, if any.
std::optional<ojson> reshapeJValues(const std::vector<std::string>& words, bool& str,
                                    std::vector<std::string>& values) {
  auto syntax198 = [](const std::string& msg) {
    return ojson(eval::errorBlock("syntax_error", msg, std::nullopt, std::nullopt, std::nullopt,
                                  "r(198)"));
  };
  // `#-#` may arrive as one word or as `#`, `-`, `#`.
  std::vector<std::string> toks;
  for (const auto& w : words) {
    const size_t dash = w.find('-', 1);
    if (w != "-" && dash != std::string::npos) {
      toks.push_back(w.substr(0, dash));
      toks.push_back("-");
      if (dash + 1 < w.size()) toks.push_back(w.substr(dash + 1));
    } else {
      toks.push_back(w);
    }
  }
  auto isInt = [](const std::string& w) {
    if (w.empty()) return false;
    size_t k = (w[0] == '-' || w[0] == '+') ? 1 : 0;
    if (k == w.size()) return false;
    for (; k < w.size(); ++k)
      if (!std::isdigit(static_cast<unsigned char>(w[k]))) return false;
    return true;
  };
  bool anyText = false;
  for (size_t k = 0; k < toks.size();) {
    if (k + 2 < toks.size() && toks[k + 1] == "-") {
      if (!isInt(toks[k]) || !isInt(toks[k + 2]))
        return ojson(eval::errorBlock("syntax_error",
                                      "'" + (isInt(toks[k]) ? toks[k + 2] : toks[k]) +
                                          "' found where integer expected",
                                      std::nullopt, std::nullopt, std::nullopt, "r(7)"));
      long long a = std::stoll(toks[k]), b = std::stoll(toks[k + 2]);
      if (a >= b) return syntax198(toks[k] + "-" + toks[k + 2] + ": invalid range");
      for (long long v = a; v <= b; ++v) values.push_back(std::to_string(v));
      k += 3;
    } else {
      if (!isInt(toks[k])) anyText = true;
      values.push_back(toks[k]);
      ++k;
    }
  }
  if (anyText && !str)
    return syntax198("you must specify option string if string values are to be specified");
  if (anyText) str = true;
  return std::nullopt;
}

}  // namespace


ojson runReshape(const std::vector<std::string>& stubsIn,
                 const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                 SessionState& session) {
  return reshapeImpl(stubsIn, opts, session, nullptr);
}

namespace {

// `definedAtwl`: set when a bare `reshape long|wide` runs by the definitions,
// carrying the atwl() that `reshape xij ..., atwl()` defined; null for a line
// the user typed (where an atwl() option is the line's own).
ojson reshapeImpl(const std::vector<std::string>& stubsIn,
                  const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                  SessionState& session, const std::string* definedAtwl) {
  // reshape.ado's syntax refusals are r(198): no subcommand, an unknown one, a
  // `long`/`wide` line without i() or j() (vs-stata bank c1e7072f2f52abf8
  // `reshape , zzabbrprobe`, 45b6defc42b71608 `reshape wide bp, j(when)`,
  // 97e39d21f5c20765 `reshape wide bp, i(patient)`).
  auto syntax198 = [](const std::string& msg) {
    return ojson(eval::errorBlock("syntax_error", msg, std::nullopt, std::nullopt, std::nullopt,
                                  "r(198)"));
  };
  const std::string sub = stubsIn.empty() ? std::string() : lower(stubsIn[0]);
  const std::vector<std::string> subArgs =
      stubsIn.empty() ? std::vector<std::string>() : std::vector<std::string>(stubsIn.begin() + 1, stubsIn.end());
  // Any subcommand but clear marks the definitions as modern syntax (ReS_ver v.2).
  auto markVersion = [&]() {
    if (reshapeChar(session, "ReS_ver").empty()) setReshapeChar(session, "ReS_ver", "v.2");
  };
  auto optionNotAllowed = [&](const std::vector<std::string>& allowed) -> std::optional<ojson> {
    for (const auto& kv : opts)
      if (std::find(allowed.begin(), allowed.end(), kv.first) == allowed.end())
        return syntax198("option " + kv.first + " not allowed");
    return std::nullopt;
  };
  // `reshape` and `reshape q[uery]`: the report of the definitions (anything
  // after the word is not read). A bare `reshape , opts` names no subcommand:
  // r(198) "invalid syntax" (vs-stata bank c1e7072f2f52abf8).
  if (sub.empty() && !opts.empty()) return syntax198("invalid syntax");
  if (sub.empty() || std::string("query").compare(0, sub.size(), sub) == 0) {
    ojson out = ojson::array({reshapeDisplay(reshapeQueryText(session))});
    markVersion();
    return out;
  }
  // `reshape err[or]`: always rc 0 (see reshapeErrorBlocks).
  if (sub.size() >= 3 && std::string("error").compare(0, sub.size(), sub) == 0) {
    ojson out = reshapeErrorBlocks(session);
    markVersion();
    return out;
  }
  // `reshape i varlist`: at most 10 names, abbreviations resolved.
  if (sub == "i" || sub == "xi") {
    std::vector<std::string> names = subArgs;
    if (sub == "i" && names.empty()) return syntax198("invalid syntax");
    if (!opts.empty()) return syntax198("invalid syntax");
    if (!names.empty()) {
      if (!session.hasData())
        return ojson(eval::errorBlock("engine_error", "variable " + names[0] + " not found",
                                      std::nullopt, std::nullopt, std::nullopt, "r(111)"));
      if (auto err = resolveByKeyNames(session, names)) return *err;
      if (sub == "i" && names.size() > 10)
        return ojson(eval::errorBlock("syntax_error", "too many variables specified", std::nullopt,
                                      std::nullopt, std::nullopt, "r(103)"));
    }
    std::string joined;
    for (const auto& nm : names) joined += (joined.empty() ? "" : " ") + nm;
    setReshapeChar(session, sub == "i" ? "ReS_i" : "Res_Xi", joined);
    markVersion();
    return ojson::array();
  }
  // `reshape j var [values] [, string]`: values are #, #-# ranges or (with
  // string) words.
  if (sub == "j") {
    if (subArgs.empty()) return syntax198("invalid syntax");
    if (auto e = optionNotAllowed({"string", "s", "st", "str", "stri", "strin"})) return *e;
    bool str = !opts.empty();
    std::vector<std::string> values;
    if (auto e = reshapeJValues(std::vector<std::string>(subArgs.begin() + 1, subArgs.end()), str,
                                values))
      return *e;
    const std::string jName = subArgs[0];
    if (reshapeVarExists(session, jName)) {
      const bool isStrVar = session.datastore()->dtype(jName) == "factor";
      if (isStrVar && !str)
        return ojson(eval::errorBlock("engine_error",
                                      "variable " + jName + " is string; specify option string",
                                      std::nullopt, std::nullopt, std::nullopt, "r(109)"));
      if (!isStrVar && str)
        return ojson(eval::errorBlock("engine_error", "variable " + jName + " is numeric",
                                      std::nullopt, std::nullopt, std::nullopt, "r(109)"));
    }
    std::string joined;
    for (const auto& v : values) joined += (joined.empty() ? "" : " ") + v;
    setReshapeChar(session, "ReS_j", jName);
    setReshapeChar(session, "ReS_jv", joined);
    setReshapeChar(session, "ReS_str", str ? "1" : "0");
    markVersion();
    return ojson::array();
  }
  // `reshape xij stubs [, atwl(chars)]`.
  if (sub == "xij") {
    if (subArgs.empty()) return syntax198("invalid syntax");
    std::string atwl;
    for (const auto& kv : opts) {
      const std::string& k = kv.first;
      if (k.size() >= 2 && std::string("atwl").compare(0, k.size(), k) == 0) {
        atwl = kv.second.isBool ? std::string() : trim(kv.second.strValue);
        continue;
      }
      return syntax198("option " + k + " not allowed");
    }
    std::string joined;
    for (const auto& v : subArgs) joined += (joined.empty() ? "" : " ") + v;
    setReshapeChar(session, "ReS_Xij", joined);
    setReshapeChar(session, "ReS_atwl", atwl);
    markVersion();
    return ojson::array();
  }
  std::string direction = sub;
  std::vector<std::string> stubs = subArgs;

  // The reshape a dataset remembers: Stata keeps the last reshape's i, j, xij and string
  // flag in the _dta characteristics ReS_i / ReS_j / ReS_Xij / ReS_str, so a bare
  // `reshape long` or `reshape wide` goes back the other way, and `reshape clear` forgets
  // them (vs-stata bank 06a2670418c4a425 `reshape wide bp, i(patient) j(when)` then
  // `reshape long`; 0bb3376e1d8c125a a bare `reshape long` with nothing remembered is
  // r(111) "data have not been reshaped yet"; c5c125951362ac58 `reshape clear`).
  auto getChar = [&](const std::string& name) -> std::optional<std::string> {
    for (const auto& c : session.characteristics)
      if (c.varname == "_dta" && c.charname == name) return c.value;
    return std::nullopt;
  };
  auto clearState = [&]() {
    auto& cs = session.characteristics;
    cs.erase(std::remove_if(cs.begin(), cs.end(),
                            [](const DtaCharacteristic& c) {
                              return c.varname == "_dta" && (c.charname.rfind("ReS_", 0) == 0 ||
                                                             c.charname == "Res_Xi");
                            }),
             cs.end());
  };
  if (direction == "clear" && stubs.empty() && opts.empty()) {
    clearState();
    return ojson::array();
  }
  if ((direction == "long" || direction == "wide") && stubs.empty() && opts.empty()) {
    const auto ri = getChar("ReS_i"), rj = getChar("ReS_j"), rx = getChar("ReS_Xij");
    // The first definition missing, in the order reshape checks them: "<cmd> not
    // defined" once anything is defined, else "data have not been reshaped yet".
    const char* missingDef = !rj.has_value() ? "reshape j"
                             : !ri.has_value() ? "reshape i"
                             : !rx.has_value() ? "reshape xij"
                                               : nullptr;
    if (missingDef != nullptr)
      return ojson(eval::errorBlock(
          "engine_error",
          reshapeHasInfo(session) ? std::string(missingDef) + " not defined"
                                  : std::string("data have not been reshaped yet"),
          std::nullopt, std::nullopt, std::nullopt, "r(111)"));
    // A j value list (`reshape j t 1 2`) restricts the reshape to those values
    // (passed on with j below). An xi list (`reshape xi v`) drops every variable
    // outside the lists: not computed by this build.
    if (!reshapeChar(session, "Res_Xi").empty())
      return engineErrorBlock(
          "reshape: a `reshape xi` list is not supported in this version of PIET; type `reshape "
          "xi` with no variables (every other variable is then kept, constant within i).");
    // Already in the remembered direction: `wide` with no j variable left, `long` with
    // the j variable already there, is a note and rc 0, not a second reshape.
    if (Datastore* cur = session.datastore()) {
      std::string jName;
      {
        std::istringstream in(*rj);
        in >> jName;
      }
      const std::vector<std::string> now = cur->names();
      const bool jThere = !jName.empty() && std::find(now.begin(), now.end(), jName) != now.end();
      if ((direction == "wide" && !jThere) || (direction == "long" && jThere)) {
        ojson note;
        note["type"] = "display";
        note["class"] = "note";
        note["text"] = direction == "wide" ? "(data are already wide)" : "(data are already long)";
        return ojson::array({note});
      }
    }
    std::vector<std::string> again = {direction};
    {
      std::istringstream in(*rx);
      for (std::string w; in >> w;) again.push_back(w);
    }
    std::vector<std::pair<std::string, eval::OptValue>> o2;
    eval::OptValue iv, jv;
    iv.strValue = *ri;
    jv.strValue = *rj;
    if (const std::string listed = reshapeChar(session, "ReS_jv"); !listed.empty())
      jv.strValue += " " + listed;
    o2.push_back({"i", iv});
    o2.push_back({"j", jv});
    if (getChar("ReS_str").value_or("0") == "1") {
      eval::OptValue sv;
      sv.isBool = true;
      sv.boolValue = true;
      o2.push_back({"string", sv});
    }
    const std::string atwlDef = reshapeChar(session, "ReS_atwl");
    return reshapeImpl(again, o2, session, &atwlDef);
  }

  // BUG-105 (옵션망): reshape accepts only i()/j() — any other residual
  // option token is a named reject, not a silent no-op.
  // BUG-233: the one copy of this vocabulary now lives in the file-scope
  // registration block (see top of file); this binding keeps every existing
  // use — including the reject net below — reading the same set.
  const std::unordered_set<std::string>& kKnownReshapeOpts = kVocabReshape.known;
  // `String` abbreviates to s (reshape.ado's syntax line), below the net's
  // 2-character prefix floor: s / st / str ... string all name it.
  std::vector<std::pair<std::string, eval::OptValue>> optsC(opts);
  bool jString = false;
  for (auto& kv : optsC) {
    if (!kv.first.empty() && kv.first.size() <= 6 && std::string("string").compare(0, kv.first.size(), kv.first) == 0) {
      kv.first = "string";
      jString = true;
    }
  }
  if (auto err = eval::rejectUnknownOptions(optsC, kKnownReshapeOpts, kVocabReshape.unimplemented)) {
    return *err;
  }
  // favor(speed | memory | space): the same reshape by a different route in Stata; the answer
  // does not depend on it, so it is read and checked and changes nothing here.
  for (const auto& kv : optsC) {
    if (kv.first != "favor") continue;
    const std::string fv = kv.second.isBool ? std::string() : lower(trim(kv.second.strValue));
    if (!fv.empty() && fv != "memory" && fv != "speed" && fv != "space")
      return syntax198("invalid favor method; option favor() requires argument speed or memory");
  }
  // j(t, string): the J() option's own `string` (reshape).
  for (auto& kv : optsC) {
    if (kv.first != "j" || kv.second.isBool) continue;
    const size_t comma = kv.second.strValue.find(',');
    if (comma == std::string::npos) continue;
    const std::string tail = lower(trim(kv.second.strValue.substr(comma + 1)));
    if (!tail.empty() && tail.size() <= 6 && std::string("string").compare(0, tail.size(), tail) == 0)
      jString = true;
    kv.second.strValue = trim(kv.second.strValue.substr(0, comma));
  }

  // atwl(chars): what stands for `@` in the long variable's name. Defined by
  // `reshape xij ..., atwl()` it works; typed on a `reshape long|wide` line it
  // never does in Stata 19.5: reshape hands it on without its comma, so it
  // becomes one more stub, `atwl(chars)`, and the line ends in r(198) "( invalid
  // name" once the j values are found (vs-stata bank faa15c92ad1df875,
  // 5d2a9edfed968391, 99c740f334eca021, aedab9fdacd9d1f4; r(498) first when no
  // stub has a numeric suffix, 43d1ab8fb80e5b60).
  std::string atwl, lineAtwl;
  for (const auto& kv : optsC)
    if (kv.first.size() >= 2 && std::string("atwl").compare(0, kv.first.size(), kv.first) == 0)
      lineAtwl = kv.second.isBool ? std::string() : trim(kv.second.strValue);
  if (definedAtwl != nullptr) atwl = *definedAtwl;

  auto [iVars, jVar] = parseIvarJvar(optsC);
  // A stub is a name, with `@` marking where j goes; `*` / `?` make none
  // (vs-stata bank df0234924a8a2e6d `reshape long bp_*, ...` r(198)).
  for (const auto& st : stubs)
    if (st.find_first_of("*?") != std::string::npos) return syntax198(st + " invalid name");
  const bool knownDirection = direction == "long" || direction == "wide";
  // Any other word is not a reshape subcommand: r(198) "invalid syntax".
  if (!knownDirection) return syntax198("invalid syntax");
  if (iVars.empty()) {
    return knownDirection && !stubs.empty()
               ? syntax198("reshape: i() option required — e.g. `reshape long inc, i(id) j(year)'")
               : engineErrorBlock(
                     "reshape: i() option required — e.g. `reshape long inc, i(id) j(year)'");
  }
  // Without j() the j variable is `_j`: `long` creates it, `wide` reads it, and
  // only a `wide` line with no `_j` in the data is r(198) "option j()
  // required" (reshape's own default; vs-stata bank 97e39d21f5c20765 `reshape
  // wide bp, i(patient)`).
  bool jDefaulted = false;
  if (!jVar.has_value() && knownDirection && !stubs.empty()) {
    jVar = std::string("_j");
    jDefaulted = true;
  }
  if (!jVar.has_value()) {
    return engineErrorBlock(
        "reshape: j() option required — e.g. `reshape long inc, i(id) j(year)'");
  }
  if (!knownDirection) {
    return engineErrorBlock("reshape: unknown direction `" + direction +
                            "'. Use `reshape long ...' or `reshape wide ...'.");
  }

  Datastore* ds = session.datastore();
  if (ds == nullptr) return engineErrorBlock("No dataset loaded.");
  const std::vector<std::string> allNames = ds->names();  // a copy: the head is replaced below
  auto hasName = [&](const std::string& n) {
    return std::find(allNames.begin(), allNames.end(), n) != allNames.end();
  };

  if (direction == "long") {
    for (const auto& v : iVars) {
      if (!hasName(v)) return engineErrorBlock("reshape long: id variable `" + v + "' not found");
    }
    if (stubs.empty()) return engineErrorBlock("reshape long: no stub variables specified");
    // The j variable is new under `long`: an existing one is r(110) "variable
    // <j> already exists" / "Data are already long." (vs-stata bank
    // 4c8f43ae854bdb03, 8c94c200753276ed).
    if (hasName(*jVar))
      return ojson(eval::errorBlock("engine_error",
                                    "variable " + *jVar + " already exists\n    Data are already long.",
                                    std::nullopt, std::nullopt, std::nullopt, "r(110)"));
  } else {
    if (stubs.empty()) return engineErrorBlock("reshape wide: no stub variables specified");
    for (const auto& v : iVars) {
      if (!hasName(v)) return engineErrorBlock("reshape wide: id variable `" + v + "' not found");
    }
    if (!hasName(*jVar)) {
      if (jDefaulted) return syntax198("option j() required");
      return engineErrorBlock("reshape wide: j variable `" + *jVar + "' not found");
    }
  }
  // From here the line's i, j and stubs are the dataset's reshape definitions,
  // whether or not the reshape then succeeds: `reshape error` after a refused
  // `reshape wide` reports on them (vs-stata bank ea6ba628b5d75230).
  // j(var values): the values after the name are reshape's j value list, read as
  // `reshape j var values [, string]` reads them (ReS_jv); reshape then works on
  // those values only.
  std::vector<std::string> jValueList;
  {
    std::vector<std::string> words;
    for (const auto& kv : optsC) {
      if (kv.first != "j" || kv.second.isBool) continue;
      std::istringstream in(kv.second.strValue);
      std::string first;
      in >> first;
      for (std::string w; in >> w;) words.push_back(w);
    }
    if (!words.empty()) {
      bool str = jString;
      if (auto e = reshapeJValues(words, str, jValueList)) {
        // reshape has cleared the definitions and set i when `reshape j` refuses
        clearState();
        std::string iJoined;
        for (const auto& v : iVars) iJoined += (iJoined.empty() ? "" : " ") + v;
        setReshapeChar(session, "ReS_ver", "v.2");
        setReshapeChar(session, "ReS_i", iJoined);
        return *e;
      }
    }
  }
  std::string jValuesJoined;
  for (const auto& v : jValueList) jValuesJoined += (jValuesJoined.empty() ? "" : " ") + v;
  {
    clearState();
    std::string iJoined, xJoined;
    for (const auto& v : iVars) iJoined += (iJoined.empty() ? "" : " ") + v;
    for (const auto& st : stubs) xJoined += (xJoined.empty() ? "" : " ") + st;
    if (!lineAtwl.empty()) xJoined += " atwl(" + lineAtwl + ")";
    setReshapeChar(session, "ReS_ver", "v.2");
    setReshapeChar(session, "ReS_i", iJoined);
    setReshapeChar(session, "ReS_j", *jVar);
    setReshapeChar(session, "ReS_jv", jValuesJoined);
    setReshapeChar(session, "ReS_str", jString ? "1" : "0");
    setReshapeChar(session, "ReS_Xij", xJoined);
    setReshapeChar(session, "ReS_atwl", atwl);
  }
  // reshape's first look at the data, before any name is made or any variable
  // other than j is read: a j that is in the data (so `wide`) must hold no
  // missing value, and a string one must hold no value that is blank or has
  // a leading or trailing blank (only the space counts, as in trim()); each is
  // r(498), whether or not a j value list was given. `" d"` would otherwise
  // name a variable `x d`.
  if (direction == "wide" && hasName(*jVar)) {
    const bool jIsStr = ds->dtype(*jVar) == "factor";
    auto refuse498 = [&](const std::string& what) {
      return ojson(eval::errorBlock("engine_error", "variable " + *jVar + " " + what, std::nullopt,
                                    std::nullopt, std::nullopt, "r(498)"));
    };
    if (jString && jIsStr) {
      const std::vector<std::string> levels = ds->varinfo(*jVar).levels;
      const int32_t* codes = ds->col(*jVar).codes();
      bool blank = false, padded = false;
      for (int64_t r = 0; r < ds->nRows(); ++r) {
        const int32_t c = codes[r];
        const std::string v = (c >= 0 && static_cast<size_t>(c) < levels.size()) ? levels[c] : "";
        if (v.find_first_not_of(' ') == std::string::npos) blank = true;
        else if (v.front() == ' ' || v.back() == ' ') padded = true;
      }
      if (blank) return refuse498("contains missing values");
      if (padded) return refuse498("has leading or trailing blanks");
    } else if (!jString && !jIsStr && ds->dtype(*jVar) == "f64") {
      const double* d = ds->col(*jVar).f64();
      const int64_t cnt = ds->col(*jVar).nbytes / static_cast<int64_t>(sizeof(double));
      for (int64_t r = 0; r < cnt; ++r)
        if (std::isnan(d[r]) || d[r] >= 8.98846567431158e307) return refuse498("contains missing values");
    }
  }
  if (!lineAtwl.empty()) {
    if (direction == "long") {
      // reshape first finds the j values in the names the stubs frame
      bool anyMatch = false, anyNumeric = false;
      for (const auto& nm : allNames)
        for (const auto& st : stubs) {
          const size_t at = st.find('@');
          const std::string l = at == std::string::npos ? st : st.substr(0, at);
          const std::string r = at == std::string::npos ? std::string() : st.substr(at + 1);
          if (nm.size() <= l.size() + r.size() || nm.compare(0, l.size(), l) != 0 ||
              nm.compare(nm.size() - r.size(), r.size(), r) != 0)
            continue;
          anyMatch = true;
          const std::string suf = nm.substr(l.size(), nm.size() - l.size() - r.size());
          if (cecon::reshape_suffix_real(suf).has_value()) anyNumeric = true;
        }
      if (!anyMatch)
        return ojson(eval::errorBlock("engine_error", "no xij variables found", std::nullopt,
                                      std::nullopt, std::nullopt, "r(111)"));
      if (!jString && !anyNumeric)
        return ojson(eval::errorBlock("engine_error",
                                      "variable " + *jVar + " contains all missing values",
                                      std::nullopt, std::nullopt, std::nullopt, "r(498)"));
    }
    return syntax198("( invalid name");
  }
  if (direction == "wide") {
    for (const auto& s : stubs) {
      const std::string longName = reshapeSubname(s, atwl);
      if (!hasName(longName))
        return engineErrorBlock("reshape wide: stub variable `" + longName + "' not found");
    }
  }
  // A stub `lft@rgt`: its fixed parts, and the long variable it names.
  auto stubLeft = [](const std::string& st) { return st.substr(0, st.find('@')); };
  auto stubRight = [](const std::string& st) {
    const size_t at = st.find('@');
    return at == std::string::npos ? std::string() : st.substr(at + 1);
  };

  std::string joinedStubs, joinedI;
  for (size_t i = 0; i < stubs.size(); ++i) {
    if (i) joinedStubs += ",";
    joinedStubs += stubs[i];
  }
  for (size_t i = 0; i < iVars.size(); ++i) {
    if (i) joinedI += ",";
    joinedI += iVars[i];
  }

  int64_t nBeforeRows = ds->nRows();
  // What the result variables take from the source ones (reshape.ado
  // mkrtmpST/Recast :1425-1464 and the wide labels): long — a stub is typed
  // by the widest of its components, with no label and its default format
  // (dc_r_long_v3 p `float|%9.0g|[]`, v4 q int); wide — each new variable
  // keeps the long stub's type and format and is labelled "<j> <stub>"
  // (dc_r_wide_v2 p1 `float|%6.2f|[1 p]`).
  const std::vector<VarInfo> cardBefore = session.varlistWithMeta(ds);
  auto typeOf = [&](const std::string& nm) -> std::optional<std::string> {
    auto it = session.varMeta.find(nm);
    if (it != session.varMeta.end() && it->second.stataType.has_value() && !it->second.stataType->empty())
      return it->second.stataType;
    if (session.implicitFloatVars.count(nm)) return std::string("float");
    return std::nullopt;
  };
  std::map<std::string, std::vector<std::string>> stubComponents;  // long: stub -> its columns
  std::set<double> longNumJ;          // long, no list: the j values the names give
  std::set<std::string> longStrJ;     //   (a string j: the suffix texts)
  if (direction == "long") {
    // (the engine's rule: the stub with the longest fixed part that frames the name)
    for (const auto& nm : allNames) {
      size_t best = stubs.size(), bestFixed = 0;
      for (size_t si = 0; si < stubs.size(); ++si) {
        const std::string l = stubLeft(stubs[si]), r = stubRight(stubs[si]);
        const size_t fixed = l.size() + r.size();
        if (nm.size() > fixed && nm.compare(0, l.size(), l) == 0 &&
            nm.compare(nm.size() - r.size(), r.size(), r) == 0 &&
            (best == stubs.size() || fixed > bestFixed)) {
          best = si;
          bestFixed = fixed;
        }
      }
      if (best == stubs.size()) continue;
      // A stub's columns are those of the j values: the listed ones, or (no list)
      // every suffix with `string`; without it the value is real() of the suffix
      // and the column is the one that value's text names (x01 gives j = 1, x1 is
      // sought and x01 is a constant, data/reshape_suffix.h); any other match
      // (incx beside inc80 inc81) is carried as a constant, as the engine does.
      const std::string l = stubLeft(stubs[best]), r = stubRight(stubs[best]);
      const std::string suf = nm.substr(l.size(), nm.size() - l.size() - r.size());
      bool own = true;
      if (!jValueList.empty()) {
        own = std::find(jValueList.begin(), jValueList.end(), suf) != jValueList.end();
      } else if (!jString) {
        const std::optional<double> v = cecon::reshape_suffix_real(suf);
        own = v.has_value() && cecon::reshape_value_text(*v) == suf;
        if (v.has_value()) longNumJ.insert(*v);
      } else {
        longStrJ.insert(suf);
      }
      if (own) stubComponents[stubs[best]].push_back(nm);
    }
  }
  // A component's j text: what stands where the stub's `@` is.
  auto suffixOf = [&](const std::string& st, const std::string& nm) {
    const size_t l = stubLeft(st).size(), r = stubRight(st).size();
    return nm.substr(l, nm.size() - l - r);
  };
  // Under `long` every variable of one stub must be all string or all numeric:
  // `input id str2 s1 s2` then `reshape long s, i(id) j(t)` is r(198) "variable
  // s2 type mismatch with other s variables" (vs-stata bank 3b1378a3d80c14b9).
  // With a numeric j only the stub's digit-suffixed variables are its own.
  if (direction == "long") {
    for (const auto& st : stubs) {
      auto it = stubComponents.find(st);
      if (it == stubComponents.end()) continue;
      std::optional<bool> firstIsStr;
      for (const auto& nm : it->second) {
        const std::string suf = suffixOf(st, nm);
        if (!jString && suf.find_first_not_of("0123456789") != std::string::npos) continue;
        const bool isStr = ds->dtype(nm) == "factor";
        if (!firstIsStr.has_value()) {
          firstIsStr = isStr;
        } else if (*firstIsStr != isStr) {
          return syntax198("variable " + nm + " type mismatch with other " + st + " variables");
        }
      }
    }
  }
  // Under `wide` a string j's values name the new variables: reshape reads them
  // as words, and a value of two words or more is r(111) "string j variable g
  // not allowed to contain spaces" (after the r(498) checks above). With a j
  // value list the values are the list's words and the data's are not read.
  // The memory route of `wide` (favor(memory), or c(reshape_favor) memory) joins
  // its pieces with merge, so a variable `_merge` in the data is r(110) before
  // the j values are read; the speed route (Stata's default) has no such check.
  if (direction == "wide" && hasName("_merge")) {
    std::string favor;
    for (const auto& kv : optsC)
      if (kv.first == "favor" && !kv.second.isBool) favor = lower(trim(kv.second.strValue));
    if (favor.empty()) {
      if (auto c = settingCValue("reshape_favor", session)) favor = lower(trim(c->text));
    }
    if (favor == "memory" || favor == "space") {
      return ojson(eval::errorBlock(
          "engine_error",
          "cannot reshape data containing variable _merge\n    Either drop or rename variable _merge.",
          std::nullopt, std::nullopt, std::nullopt, "r(110)"));
    }
  }
  if (direction == "wide" && jString && jValueList.empty() && ds->dtype(*jVar) == "factor") {
    const std::vector<std::string> levels = ds->varinfo(*jVar).levels;
    std::vector<char> used(levels.size(), 0);
    const int32_t* codes = ds->col(*jVar).codes();
    for (int64_t r = 0; r < ds->nRows(); ++r)
      if (codes[r] >= 0 && static_cast<size_t>(codes[r]) < levels.size()) used[codes[r]] = 1;
    for (size_t li = 0; li < levels.size(); ++li) {
      if (!used[li]) continue;
      std::istringstream in(levels[li]);
      std::string w1, w2;
      if (in >> w1 >> w2) {
        return ojson(eval::errorBlock(
            "engine_error",
            "string j variable " + *jVar + " not allowed to contain spaces;\nencode string "
            "variable " + *jVar + " into a numeric variable and use the new numeric variable as "
            "the j variable",
            std::nullopt, std::nullopt, std::nullopt, "r(111)"));
      }
    }
  }
  // Under `wide` a numeric j names the new variables, so its values must be
  // non-negative integers: j = -1 and 1.5 is r(198) "invalid syntax" (vs-stata
  // bank 2e6d49c4fe70f679).
  if (direction == "wide" && !jString && ds->dtype(*jVar) == "f64") {
    const double* d = ds->col(*jVar).f64();
    const int64_t cnt = ds->col(*jVar).nbytes / static_cast<int64_t>(sizeof(double));
    for (int64_t r = 0; r < cnt; ++r) {
      if (std::isnan(d[r]) || d[r] >= 8.98846567431158e307) continue;
      if (d[r] < 0 || d[r] != std::floor(d[r])) return syntax198("invalid syntax");
    }
  }
  struct WideStubMeta {
    std::optional<std::string> type;
    std::string format;
  };
  std::map<std::string, WideStubMeta> wideStubMeta;
  if (direction == "wide") {
    for (const auto& st : stubs) {
      const std::string longName = reshapeSubname(st, atwl);
      WideStubMeta wm;
      wm.type = typeOf(longName);
      for (const VarInfo& v : cardBefore)
        if (v.name == longName) wm.format = session.displayFormat(v);
      wideStubMeta[st] = wm;
    }
  }
  // (cobra reshape --stata drops PIET's hidden `__piet_*` columns itself.)
  const std::string reshapeData = ds->path();
  std::string outPath = nextPath(session.workdir(), "reshape_" + direction);
  std::vector<std::string> args = {"reshape", direction,  "--data", reshapeData, "--stubs",
                                    joinedStubs, "--i",    joinedI,  "--j",      *jVar,
                                    "--stata", "--out",   outPath};
  if (jString) args.push_back("--string");
  if (!atwl.empty()) {
    args.push_back("--atwl");
    args.push_back(atwl);
  }
  if (!jValueList.empty()) {
    args.push_back("--jvalues");
    args.push_back(jValuesJoined);
  }
  // What reshape notes along the way with a j value list: under long each listed
  // value a stub has no variable for ("(variable inc79 not found)": it is made
  // missing), under wide each listed value no observation has ("(no data for t ==
  // 3)"). Without a list every value comes from the data.
  ojson listNotes = ojson::array();
  auto addListNote = [&](const std::string& text) {
    ojson b;
    b["type"] = "display";
    b["class"] = "note";
    b["text"] = text;
    listNotes.push_back(b);
  };
  if (!jValueList.empty() && direction == "long") {
    for (const auto& v : jValueList)
      for (const auto& st : stubs)
        if (!hasName(reshapeSubname(st, v)))
          addListNote("(variable " + reshapeSubname(st, v) + " not found)");
  }
  // Without a list the j values come from the names, and a stub with no column
  // under a value's text is noted the same way: `x01 x02` give j = 1 2 and
  // "(variable x1 not found)", "(variable x2 not found)".
  if (jValueList.empty() && direction == "long") {
    std::vector<std::string> texts;
    if (jString) {
      texts.assign(longStrJ.begin(), longStrJ.end());
    } else {
      for (double v : longNumJ) texts.push_back(cecon::reshape_value_text(v));
    }
    for (const auto& v : texts)
      for (const auto& st : stubs)
        if (!hasName(reshapeSubname(st, v)))
          addListNote("(variable " + reshapeSubname(st, v) + " not found)");
  }
  CobraRunResult cr;
  {
    // BUG-394 (2026-09-02): onto the resident plane. The one stateless dependency
    // below — reading the post-reshape j column for `long` — now goes through the
    // §38 column fetch (one column, not the whole frame) with the materialized
    // head as the fallback, instead of opening the --out file that no longer exists.
    SessionState::ResidentEligible residentReshape(session);
    cr = runCobra(args);
  }
  if (!cr.ok) {
    CobraError ce = errorFromRaw(cr);
    // reshape.ado's refusals leave the data as they were (dc_r_long_nostr
    // r(498), dc_r_long_idup r(9), dc_r_wide_jmiss r(498), dc_r_wide_jdup
    // r(9), dc_r_wide_notconst r(9), dc_r_wide_nostr r(109)).
    for (const char* rc : {"498", "9", "109"}) {
      if (ce.code != std::string("reshape_") + rc) continue;
      // A wide r(9) leaves the data sorted the way reshape.ado's check sorted
      // them (the engine names that sort in the error's detail).
      if (direction == "wide" && ce.code == "reshape_9" && !ce.detail.empty()) {
        std::vector<std::string> sortKeys;
        std::istringstream in(ce.detail);
        for (std::string w; in >> w;) sortKeys.push_back(w);
        ojson sorted = runSort(sortKeys, session);
        if (sorted.is_object() && sorted.value("type", std::string()) == "error") return sorted;
      }
      return ojson(eval::errorBlock("engine_error", ce.what(), std::nullopt, std::nullopt,
                                    std::nullopt, std::string("r(") + rc + ")"));
    }
    if (ce.code == "missing_column")
      return ojson(eval::errorBlock("engine_error", ce.what(), std::nullopt, std::nullopt,
                                    std::nullopt, std::string("r(111)")));
    return engineErrorBlock(cobraErrorStr(ce), ce.code);
  }

  // j_values: reshape.py's all_suffixes / sorted unique j-values, formatted
  // as strings. The output hbin's j_var column HOLDS exactly these values
  // (long: the melted j column; wide: unaffected, so read from the ORIGINAL
  // dataset instead) — read back rather than re-deriving stub-suffix
  // discovery logic, avoiding a second bug-for-bug reimplementation.
  std::vector<std::string> jValues;
  {
    Datastore* srcForJ = (direction == "long") ? nullptr : ds;  // wide: j_var lives pre-reshape
    std::unique_ptr<Datastore> outDsHolder;
    Datastore* jDs = srcForJ;
    if (direction == "long") {
      session.load(outPath);  // adopt the result first (resident: a virtual head; stateless: the file)
      std::string jFetchPath;
      outDsHolder = fetchColumns(session, {*jVar}, session.workdir(), &jFetchPath);
      jDs = outDsHolder ? outDsHolder.get() : session.datastore();
    }
    if (jDs != nullptr && jDs->has(*jVar) && jDs->dtype(*jVar) == "factor") {
      // A string j: its distinct texts in byte order are the suffixes.
      std::set<std::string> texts;
      for (const auto& lv : jDs->varinfo(*jVar).levels)
        if (!lv.empty()) texts.insert(lv);
      jValues.assign(texts.begin(), texts.end());
    } else if (jDs != nullptr && jDs->has(*jVar) && jDs->dtype(*jVar) == "f64") {
      const double* d = jDs->col(*jVar).f64();
      int64_t count = jDs->col(*jVar).nbytes / static_cast<int64_t>(sizeof(double));
      std::vector<double> uniq;
      for (int64_t i = 0; i < count; ++i) {
        if (!std::isnan(d[i])) uniq.push_back(d[i]);
      }
      std::sort(uniq.begin(), uniq.end());
      uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
      for (double v : uniq) {
        // reshape.py's j-value formatting: integer-valued -> plain int
        // string (matches _j_suffix's convention, str(int(v)) when
        // float(v)==int(float(v))).
        if (v == static_cast<double>(static_cast<long long>(v))) {
          jValues.push_back(std::to_string(static_cast<long long>(v)));
        } else {
          std::ostringstream oss;
          oss << v;
          jValues.push_back(oss.str());
        }
      }
    }
  }

  // wide with a j value list: the listed values with observations, in list order
  // (the engine made their columns only), each as listed: its text names the
  // columns (`j(t 01 2)` makes x01).
  if (!jValueList.empty() && direction == "wide") {
    std::vector<std::string> kept;
    for (const auto& v : jValueList) {
      std::optional<std::string> match;  // the value as the data's j holds it
      for (const auto& jv : jValues) {
        bool same;
        if (jString) {
          same = jv == v;
        } else {
          char* e1 = nullptr;
          char* e2 = nullptr;
          const double a = std::strtod(jv.c_str(), &e1), b = std::strtod(v.c_str(), &e2);
          same = *e1 == '\0' && *e2 == '\0' && a == b;
        }
        if (same) {
          match = jv;
          break;
        }
      }
      if (!match.has_value()) {
        addListNote("(no data for " + *jVar + " == " + v + ")");
      } else if (std::find(kept.begin(), kept.end(), v) == kept.end()) {
        kept.push_back(v);
      }
    }
    jValues = kept;
  }
  if (direction != "long") session.load(outPath);  // BUG-394: `long` adopted above
  Datastore* outDs = session.datastore();
  int64_t nAfterRows = outDs ? outDs->nRows() : 0;
  int64_t nWide = (direction == "long") ? nBeforeRows : nAfterRows;
  int64_t nLong = (direction == "long") ? nAfterRows : nBeforeRows;
  size_t k = jValues.size();

  // The result's storage types, formats and labels (see wideStubMeta above).
  {
    auto widen = [](const std::optional<std::string>& a, const std::optional<std::string>& b)
        -> std::optional<std::string> {
      if (!a.has_value()) return b;
      if (!b.has_value()) return a;
      const int wa = strWidthOf(*a), wb = strWidthOf(*b);
      if (wa >= 0 || wb >= 0) return wa >= wb ? a : b;
      if (*a == "strL" || *b == "strL") return std::string("strL");
      return appendPromotedType(a, b);
    };
    if (direction == "long") {
      for (const auto& st : stubs) {
        std::optional<std::string> t;
        for (const auto& comp : stubComponents[st]) {
          t = widen(t, typeOf(comp));
          session.forgetVarPlanes(comp);
        }
        // A stub with no column under any j value is all missing, a byte.
        if (stubComponents[st].empty()) t = std::string("byte");
        const std::string longName = reshapeSubname(st, atwl);
        session.forgetVarPlanes(longName);
        if (t.has_value()) session.varMeta[longName].stataType = *t;
      }
      // j: the smallest type that holds it (byte 1/2, int for years), or the
      // widest suffix's str# (dc_r_long_v2 t byte, dc_r_long_year_v2 year int,
      // dc_r_long_string t str2).
      session.forgetVarPlanes(*jVar);
      if (jString) {
        // (stubComponents holds copies: the pre-reshape Datastore is gone.)
        size_t w = 1;
        for (const auto& [st, comps] : stubComponents)
          for (const auto& nm : comps) w = std::max(w, suffixOf(st, nm).size());
        session.varMeta[*jVar].stataType = "str" + std::to_string(w);
      } else if (!jValues.empty()) {
        double lo = 0, hi = 0;
        bool integral = true, first = true;
        for (const auto& jv : jValues) {
          double v = 0;
          try { v = std::stod(jv); } catch (...) { integral = false; break; }
          if (v != std::floor(v)) integral = false;
          lo = first ? v : std::min(lo, v);
          hi = first ? v : std::max(hi, v);
          first = false;
        }
        std::string t = "float";
        if (integral) {
          if (lo >= -127 && hi <= 100) t = "byte";
          else if (lo >= -32767 && hi <= 32740) t = "int";
          else t = "long";
        }
        session.varMeta[*jVar].stataType = t;
      }
    } else {
      // The long stubs go first, all of them: a stub can share its name with
      // another stub's new column (`reshape wide bp bp2, j(when)` makes bp2
      // from bp), and forgetting `bp2` after bp's columns were typed dropped
      // the int it had just been given (r(width) 18 where StataBE has 16).
      for (const auto& st : stubs) session.forgetVarPlanes(reshapeSubname(st, atwl));
      for (const auto& st : stubs) {
        const WideStubMeta& wm = wideStubMeta[st];
        const std::string longName = reshapeSubname(st, atwl);
        for (const auto& jv : jValues) {
          const std::string nm = reshapeSubname(st, jv);
          session.forgetVarPlanes(nm);
          VarMeta& vm = session.varMeta[nm];
          if (wm.type.has_value()) vm.stataType = *wm.type;
          if (!wm.format.empty()) vm.format = wm.format;
          vm.label = jv + " " + longName;
        }
      }
      session.forgetVarPlanes(*jVar);
    }
  }
  // reshape leaves r(N) = the result's _N (dc_r_long_r 6, dc_r_wide_r 3): its
  // report (reshape.ado Report1) runs `quietly desc, short` on the reshaped
  // data, so r() is describe's whole set (the vs-stata truth bank: r(N) 48,
  // r(k) 15, r(width) 44, r(changed) 1 and the edition limits after `reshape
  // wide fatal beertax, i(state) j(year)`).
  // The ado rebuilds the data through a saved file, which carries only the value labels some
  // variable still uses: a set whose last variable went away (the j variable of a wide
  // reshape) is gone from `label list` too.
  {
    std::set<std::string> present, used;
    if (outDs != nullptr)
      for (const auto& nm : outDs->names()) present.insert(nm);
    for (const auto& [var, lbl] : session.varLblname)
      if (present.count(var)) used.insert(lbl);
    for (auto it = session.labelDefs.begin(); it != session.labelDefs.end();) {
      if (used.count(it->first)) {
        ++it;
        continue;
      }
      session.labelSeq.erase(it->first);
      it = session.labelDefs.erase(it);
    }
    // wide: the sets that survive come back through that saved file, which is read in the
    // order `label dir` listed them, so the newest set before is the oldest after
    // (vs-stata bank 95f953face897afd: bplong's when, sex, agegrp list as agegrp, sex
    // after `reshape wide bp, i(patient) j(when)`).
    if (direction == "wide") {
      const std::vector<std::string> before = session.labelSetOrder();
      for (const auto& name : before) session.stampLabelSet(name);
    }
  }
  // remember this reshape for a bare `reshape long|wide` later (see the top of this function)
  {
    auto& cs = session.characteristics;
    cs.erase(std::remove_if(cs.begin(), cs.end(),
                            [](const DtaCharacteristic& c) {
                              return c.varname == "_dta" && (c.charname.rfind("ReS_", 0) == 0 ||
                                                             c.charname == "Res_Xi");
                            }),
             cs.end());
    std::string iJoined;
    for (const auto& v : iVars) iJoined += (iJoined.empty() ? "" : " ") + v;
    std::string xJoined;
    for (const auto& st : stubs) xJoined += (xJoined.empty() ? "" : " ") + st;
    // The j values found are not kept (ReS_jv stays undefined, as after Stata's
    // reshape): a later bare reshape finds them again. A list the user gave is.
    cs.push_back({"_dta", "ReS_ver", "v.2"});
    cs.push_back({"_dta", "ReS_i", iJoined});
    cs.push_back({"_dta", "ReS_j", *jVar});
    // a j value list typed by the user stays defined (reshape j stores it)
    if (!jValuesJoined.empty()) cs.push_back({"_dta", "ReS_jv", jValuesJoined});
    cs.push_back({"_dta", "ReS_Xij", xJoined});
    if (!atwl.empty()) cs.push_back({"_dta", "ReS_atwl", atwl});
    cs.push_back({"_dta", "ReS_str", jString ? "1" : "0"});
    // The report's record of each stub: its wide names and its long name.
    for (size_t si = 0; si < stubs.size(); ++si) {
      std::string wideNames;
      for (const auto& v : jValues)
        wideNames += (wideNames.empty() ? "" : " ") + reshapeSubname(stubs[si], v);
      cs.push_back({"_dta", "ReS_Xij_wide" + std::to_string(si + 1), wideNames});
      cs.push_back({"_dta", "ReS_Xij_long" + std::to_string(si + 1), reshapeSubname(stubs[si], atwl)});
    }
    cs.push_back({"_dta", "ReS_Xij_n", std::to_string(stubs.size())});
  }
  postDescribeResults(session, "reshape");
  ojson result = mutationResult(session, "reshape");
  result["direction"] = direction;
  result["n_wide"] = nWide;
  result["n_long"] = nLong;
  ojson jArr = ojson::array();
  for (const auto& j : jValues) jArr.push_back(j);
  result["j_values"] = jArr;
  std::ostringstream note;
  if (direction == "long") {
    note << "(" << nWide << " obs × " << k << " waves = " << nLong << " obs in long format)";
  } else {
    note << "(" << nLong << " obs → " << nWide << " obs × " << k
        << " waves in wide format)";
  }
  result["note"] = note.str();
  if (!listNotes.empty()) {
    listNotes.push_back(std::move(result));
    return listNotes;
  }
  return result;
}

}  // namespace
}
