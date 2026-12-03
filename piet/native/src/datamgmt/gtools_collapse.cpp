// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// gcollapse's and fcollapse's options beyond collapse's own: each one is a step around an ordinary
// collapse line of the same flavor, so the statistics, types, formats and labels stay the collapse
// arm's (runCollapse); this file only adds what the option adds.
//
//   merge      the collapsed values are joined back onto every observation of their group in the
//              sample (missing outside it), in new variables; a target that names a source or an
//              existing variable needs `replace` (gcollapse: r(110) "merge targets also sources
//              with no replace", "merge targets exist with no replace"). fcollapse names an
//              unnamed target stat_var under merge.
//   freq()     the number of observations in each group: gcollapse's freq(name) labelled
//              "(freq) ", double when another statistic of the call is not a count, else long,
//              %8.0g; fcollapse's freq (named _freq) or freqvar(name), "Frequency", in the
//              smallest integer type that holds it (vs-stata bank d4f01449b06e65c6,
//              bba1fb6e0390923e, 026b8ea7044bc7f8).
//   double     every result that is not an integer count is stored as double (646c48dbe7b9289d).
//   sumcheck   a sum of a byte/int/long source is stored as the smallest integer type holding the
//              sum of its absolute values over the sample (b4bedb1d1054d486: long).
//   missing    (deprecated, and announced so) a sum of a group with no nonmissing value is missing.
//   wildparse  rename-style targets: `(stat) new* = old*`.
//   (gini), (gini dropneg), (gini keepneg)  gtools' Gini (gstats_compute.cpp gtStatistic), which
//              collapse has not: each group's value goes into a helper column constant over the
//              group's sample rows, which the collapse line takes as (max); float, or double
//              under `double`; labelled "(gini) <source label>".
//   rawstat()  target names (not sources) whose statistic ignores the weights; a name that is no
//              target is gtools' warning; without weights it changes nothing.
//   benchmark  the run's steps are timed, in gtools' nine lines.
//   pool(#)    (fcollapse) memory only; fcollapse keeps only the sources and the weight before it
//              collapses, which leaves r(k_drop) the number of variables that dropped
//              (6ec8d811e41f5159: 11).
//   method()   (fcollapse) the hash method: speed only.
//   unsorted, compress, recast, forceio, forcemem, hashmethod, oncollision (gcollapse): speed or
//              memory only; the results are the same.
#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "io/win_compat.h"
#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/session.h"
#include "piet/eval/tokenizer.h"
#include "piet/handlers/gtools_aliases.h"
#include "piet/loops.h"
#include "piet/mutation_result.h"
#include "piet/scratch_seq.h"
#include "piet/session_state.h"
#include "piet/storage_type.h"
#include "piet/strutil.h"
#include "column_write_support.h"
#include "gtools_internal.h"

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace column_write_detail;

namespace {

ojson rcErr(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

const std::set<std::string>& gcollapseExtras() {
  static const std::set<std::string> k = {
      "benchmark", "benchmarklevel", "compress", "freq", "merge", "replace",
      "missing", "rawstat", "sumcheck", "unsorted", "wildparse", "recast", "forceio",
      "forcemem", "noinit", "init", "ds", "nods", "forcestrl", "hashmethod", "oncollision"};
  return k;
}

const std::set<std::string>& fcollapseExtras() {
  static const std::set<std::string> k = {"freq", "freqvar", "merge", "method", "pool",
                                          "register"};
  return k;
}

// gcollapse's BENCHmark and WILDparse abbreviations (StataBE 19.5: bench .. benchmar, wild ..).
std::string canonicalKey(const std::string& flavor, const std::string& k) {
  if (flavor != "gcollapse") return k;
  if (k.size() >= 5 && std::string("benchmark").compare(0, k.size(), k) == 0) return "benchmark";
  if (k.size() >= 10 && std::string("benchmarklevel").compare(0, k.size(), k) == 0)
    return "benchmarklevel";
  if (k.size() >= 4 && std::string("wildparse").compare(0, k.size(), k) == 0) return "wildparse";
  return k;
}

struct Item {
  std::string stat, target, source;
  bool named = false;  // target written as target=source
  std::string giniOf;  // a (gini) item: its statistic, and its source's label (or name)
  std::string label0;
};

// The clist's items in order; sources unabbreviated, wildcards expanded (wildparse: a target
// pattern takes the text its source pattern's `*` matched).
std::optional<ojson> parseClist(SessionState& session, const std::string& clist, bool wild,
                                std::vector<Item>* out) {
  std::string stat = "mean";
  size_t pos = 0;
  while (pos < clist.size()) {
    while (pos < clist.size() && std::isspace(static_cast<unsigned char>(clist[pos]))) ++pos;
    if (pos >= clist.size()) break;
    if (clist[pos] == '(') {
      const size_t close = clist.find(')', pos);
      if (close == std::string::npos) return rcErr("unmatched parenthesis", 198);
      stat = strutil::trim(clist.substr(pos + 1, close - pos - 1));
      pos = close + 1;
      continue;
    }
    size_t end = pos;
    while (end < clist.size() && !std::isspace(static_cast<unsigned char>(clist[end])) &&
           clist[end] != '(')
      ++end;
    std::string tok = clist.substr(pos, end - pos);
    pos = end;
    std::string target;
    size_t p2 = pos;
    while (p2 < clist.size() && std::isspace(static_cast<unsigned char>(clist[p2]))) ++p2;
    if (tok.find('=') != std::string::npos || (p2 < clist.size() && clist[p2] == '=')) {
      if (tok.find('=') == std::string::npos) {
        target = tok;
        pos = p2 + 1;
        tok.clear();
      } else {
        target = tok.substr(0, tok.find('='));
        tok = tok.substr(tok.find('=') + 1);
      }
      if (tok.empty()) {
        while (pos < clist.size() && std::isspace(static_cast<unsigned char>(clist[pos]))) ++pos;
        size_t e2 = pos;
        while (e2 < clist.size() && !std::isspace(static_cast<unsigned char>(clist[e2]))) ++e2;
        tok = clist.substr(pos, e2 - pos);
        pos = e2;
      }
    }
    std::vector<std::string> sources;
    if (auto e = resolveVars(session, {tok}, &sources)) return e;
    if (!target.empty() && target.find('*') != std::string::npos) {
      if (!wild) return rcErr(target + " invalid name", 198);
      const size_t star = tok.find('*');
      if (star == std::string::npos || tok.find('*', star + 1) != std::string::npos)
        return ojson(eval::unsupportedCommand(
            "gcollapse, wildparse with this target pattern", std::nullopt, std::nullopt,
            "refused:gcollapse_wildparse_pattern", eval::UnsupportedCommandKind::kNotImplemented));
      const std::string pre = tok.substr(0, star), post = tok.substr(star + 1);
      for (const auto& s : sources) {
        const std::string mid = s.substr(pre.size(), s.size() - pre.size() - post.size());
        std::string t = target;
        t.replace(t.find('*'), 1, mid);
        out->push_back({stat, t, s, true});
      }
      continue;
    }
    if (!target.empty() && sources.size() != 1) return rcErr("invalid syntax", 198);
    for (const auto& s : sources) out->push_back({stat, target.empty() ? s : target, s, !target.empty()});
  }
  return std::nullopt;
}

std::string clistText(const std::vector<Item>& items) {
  std::string out, last;
  for (const auto& it : items) {
    if (it.stat != last) {
      out += (out.empty() ? "" : " ") + std::string("(") + it.stat + ")";
      last = it.stat;
    }
    out += " " + it.target + "=" + it.source;
  }
  return out;
}

ojson runLines(SessionState& session, const std::vector<std::string>& lines) {
  for (const auto& l : lines) {
    ojson r = dispatch(l, session);
    if (auto e = firstError(r)) return *e;
  }
  return ojson();
}

std::string smallestIntType(double hi) {
  if (hi > 2147483620.0) return "double";
  if (hi > 32740.0) return "long";
  if (hi > 100.0) return "int";
  return "byte";
}

}  // namespace

bool gtoolsCollapseNeedsExtras(const eval::ParsedCommand& parsed, const std::string& flavor) {
  const auto& extras = flavor == "gcollapse" ? gcollapseExtras() : fcollapseExtras();
  for (const auto& kv : parsed.opts)
    if (extras.count(canonicalKey(flavor, kv.first)) != 0) return true;
  // gcollapse's (gini) statistics are computed in this file.
  if (flavor == "gcollapse") {
    std::string clist;
    for (const auto& w : parsed.varlist) clist += " " + w;
    if (std::regex_search(strutil::lower(clist), std::regex(R"(\(\s*gini\b)"))) return true;
  }
  return false;
}

ojson runGtoolsCollapse(const eval::ParsedCommand& parsed, SessionState& session,
                        const std::string& flavor) {
  const auto t0 = std::chrono::steady_clock::now();
  const bool g = flavor == "gcollapse";
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  // The options this file reads; the rest go to the collapse line as typed.
  bool merge = false, replace = false, sumcheck = false, missingOpt = false;
  bool wild = false, benchmark = false, haveFreq = false, append = false;
  std::string freqName, method, rawstat;
  std::optional<std::string> pool;
  std::vector<std::pair<std::string, eval::OptValue>> pass;
  std::string byText;
  for (const auto& kv : parsed.opts) {
    const std::string k = canonicalKey(flavor, kv.first);
    const eval::OptValue& v = kv.second;
    const std::string val = v.isBool ? std::string() : strutil::trim(v.strValue);
    if (k == "merge") merge = true;
    else if (k == "replace" && g) replace = true;
    else if (k == "double" && g) pass.emplace_back(k, v);  // the collapse stores them as double
    else if (k == "sumcheck" && g) sumcheck = true;
    else if (k == "missing" && g) missingOpt = true;
    else if (k == "wildparse" && g) wild = true;
    else if (k == "benchmark" || k == "benchmarklevel") benchmark = benchmark || g;
    else if (k == "rawstat" && g) rawstat = val;
    else if (k == "freq") {
      haveFreq = true;
      if (g) {
        if (v.isBool || val.empty()) return rcErr("option freq() incorrectly specified", 198);
        freqName = val;
      } else if (!v.isBool && !val.empty()) {
        freqName = val;  // FREQvar() at its four-letter minimum
      } else if (freqName.empty()) {
        freqName = "_freq";
      }
    } else if (k == "freqvar" && !g) {
      if (v.isBool || val.empty()) return rcErr("option freqvar() incorrectly specified", 198);
      haveFreq = true;
      freqName = val;
    } else if (k == "method" && !g) {
      method = val;
    } else if (k == "pool" && !g) {
      pool = val;
    } else if (k == "register" && !g) {
      if (v.isBool || val.empty()) return rcErr("option register incorrectly specified", 198);
      // A registered name is a Mata function `aggregate_<name>()` of the user's own.
      return ojson(eval::unsupportedCommand("fcollapse, register()", std::nullopt, std::nullopt,
                                            "refused:fcollapse_register",
                                            eval::UnsupportedCommandKind::kNotImplemented));
    } else if (g && (k == "unsorted" || k == "compress" || k == "recast" || k == "forceio" ||
                     k == "forcemem" || k == "noinit" || k == "init" || k == "ds" || k == "nods" ||
                     k == "forcestrl" || k == "hashmethod" || k == "oncollision")) {
      // speed, memory or parsing of `-` only; nothing in the result depends on them
    } else {
      if (k == "by" && !v.isBool) byText = val;
      if (k == "append") append = true;
      pass.emplace_back(k, v);
    }
  }
  if (!g && merge && append) return rcErr("cannot append and merge at the same time", 198);
  if (pool.has_value()) {
    double p = 0;
    if (!parseStrictDouble(*pool, &p) || std::trunc(p) != p || p < 1)
      return rcErr("option pool() incorrectly specified", 198);
  }
  if (!rawstat.empty() && parsed.weightVar.has_value() && !parsed.weightVar->empty())
    return ojson(eval::unsupportedCommand("gcollapse, rawstat() with weights", std::nullopt,
                                          std::nullopt, "refused:gcollapse_rawstat_weights",
                                          eval::UnsupportedCommandKind::kNotImplemented));
  std::vector<std::string> byVars;
  if (!byText.empty()) {
    if (auto e = resolveVars(session, splitWs(byText), &byVars)) return *e;
  }
  // The clist as items (the pre-comma words, qualifiers already taken out).
  std::string clist;
  for (const auto& w : parsed.varlist) clist += (clist.empty() ? "" : " ") + w;
  std::vector<Item> items;
  if (!strutil::trim(clist).empty()) {
    if (auto e = parseClist(session, clist, wild, &items)) return *e;
  }
  const auto tParse = std::chrono::steady_clock::now();
  std::vector<ojson> notes;
  if (!rawstat.empty()) {
    // rawstat() names targets (a source without a target is its own target); percent cannot be
    // one; naming none of them is gtools' warning, and the call goes on.
    const std::vector<std::string> names = splitWs(rawstat);
    int selective = 0;
    for (const auto& it : items) {
      if (std::find(names.begin(), names.end(), it.target) == names.end()) continue;
      if (it.stat == "percent") return rcErr("rawstat cannot be requested for percent", 198);
      ++selective;
    }
    if (selective == 0)
      notes.push_back(displayBlock("Warning: rawstat requested but none of the variables are targets"));
  }
  // Under merge fcollapse names an unnamed target stat_var.
  if (merge && !g)
    for (auto& it : items)
      if (!it.named) it.target = it.stat + "_" + it.source;
  if (missingOpt)
    for (auto& it : items)
      if (it.stat == "sum") it.stat = "nansum";
  if (merge && !replace) {
    std::set<std::string> sources;
    for (const auto& it : items) sources.insert(it.source);
    std::string clash, exist;
    for (const auto& it : items) {
      if (sources.count(it.target)) clash += (clash.empty() ? "" : " ") + it.target;
      else if (columnExists(session, it.target)) exist += (exist.empty() ? "" : " ") + it.target;
    }
    if (g && !clash.empty()) return rcErr("merge targets also sources with no replace: " + clash, 110);
    if (g && !exist.empty()) return rcErr("merge targets exist with no replace: " + exist, 110);
    if (!g && (!clash.empty() || !exist.empty()))
      return rcErr("variable " + (clash.empty() ? exist : clash) + " already defined", 110);
  }
  if (missingOpt)
    notes.push_back(displayBlock("Option -missing- is deprecated. Use (nansum) or (rawnansum) instead."));

  // The collapse line.
  std::string qual;
  if (parsed.weightVar.has_value() && !parsed.weightVar->empty())
    qual += " [" + parsed.weightType.value_or("aweight") + "=" + *parsed.weightVar + "]";
  if (parsed.ifExpr.has_value() && !parsed.ifExpr->empty()) qual += " if " + *parsed.ifExpr;
  if (parsed.inRange.has_value() && !parsed.inRange->empty()) qual += " in " + *parsed.inRange;
  const std::string one = "__piet_gc_one", ord = "__piet_gc_ord", touse = "__piet_gc_touse",
                    key = "__piet_gc_key";
  std::vector<std::string> helpers;
  auto cleanup = [&]() {
    std::vector<std::string> there;
    for (const auto& h : helpers)
      if (columnExists(session, h)) there.push_back(h);
    if (!there.empty()) dropColumns(session, there);
  };
  // (gini): the group values in helper columns, collapsed as (max) (see the file header).
  {
    bool asDouble = false;
    for (const auto& kv : pass) asDouble = asDouble || kv.first == "double";
    gtools_detail::GtSample gs;
    bool built = false;
    int k = 0;
    for (auto& it : items) {
      if (!g) break;  // fcollapse has no Gini
      std::string st = strutil::lower(strutil::trim(it.stat));
      st = std::regex_replace(st, std::regex(R"([ |]+)"), "|");
      if (st != "gini" && st != "gini|dropneg" && st != "gini|keepneg") continue;
      if (!built) {
        if (auto e = gtools_detail::gtBuildSample(session, parsed, byVars, &gs)) {
          cleanup();
          return *e;
        }
        built = true;
      }
      Datastore* ds = session.datastore();
      if (ds->dtype(it.source) != "f64") {
        cleanup();
        return rcErr("type mismatch", 109);
      }
      const std::vector<double> x = columnDoubles(*ds, it.source);
      std::vector<std::string> cells(x.size());
      for (const auto& grp : gs.groups) {
        std::vector<double> gx, gw;
        for (size_t r : grp) {
          gx.push_back(x[r]);
          gw.push_back(gs.w[r]);
        }
        bool known = false;
        const double v = gtools_detail::gtStatistic(st, gx, gw, gs.wkind, &known);
        for (size_t r : grp) cells[r] = std::isfinite(v) ? numCell(v) : std::string();
      }
      const std::string helper = "__piet_gc_gini" + std::to_string(k++);
      if (auto e = setColumn(session, helper, cells, false, true, asDouble ? "double" : "float")) {
        cleanup();
        return *e;
      }
      helpers.push_back(helper);
      it.giniOf = st;
      it.label0 = it.source;
      for (const VarInfo& v : session.datastore()->varlist())
        if (v.name == it.source && !v.label.empty()) it.label0 = v.label;
      auto vm = session.varMeta.find(it.source);
      if (vm != session.varMeta.end() && vm->second.label.has_value() && !vm->second.label->empty())
        it.label0 = *vm->second.label;
      it.stat = "max";
      it.source = helper;
    }
  }
  std::string body = clistText(items);
  if (haveFreq) {
    if (auto e = firstError(dispatch("quietly generate byte " + one + " = 1", session))) return *e;
    helpers.push_back(one);
    body += " (rawsum) " + freqName + "=" + one;
  }
  std::vector<std::string> mergeBy = byVars;
  std::string tmpDta;
  if (merge) {
    std::vector<std::string> pre = {"quietly generate double " + ord + " = _n"};
    helpers.push_back(ord);
    std::string mark = "quietly generate byte " + touse + " = 1";
    if (parsed.ifExpr.has_value() && !parsed.ifExpr->empty()) mark += " if " + *parsed.ifExpr;
    if (parsed.inRange.has_value() && !parsed.inRange->empty()) mark += " in " + *parsed.inRange;
    pre.push_back(mark);
    helpers.push_back(touse);
    if (mergeBy.empty()) {
      pre.push_back("quietly generate byte " + key + " = 1");
      helpers.push_back(key);
      mergeBy = {key};
    }
    ojson e = runLines(session, pre);
    if (!e.is_null()) {
      cleanup();
      return e;
    }
  }
  std::string optText;
  for (const auto& kv : pass) {
    if (kv.first == "by") continue;
    optText += " " + kv.first + (kv.second.isBool ? "" : "(" + kv.second.strValue + ")");
  }
  std::string byJoined;
  for (const auto& b : mergeBy) byJoined += (byJoined.empty() ? "" : " ") + b;
  const std::string line = flavor + " " + body + qual + "," +
                           (byJoined.empty() ? std::string() : " by(" + byJoined + ")") + optText;
  // fcollapse's pool keeps only the sources and the weight before collapsing.
  double kDrop = -1;
  if (pool.has_value()) {
    std::set<std::string> keep;
    for (const auto& it : items) keep.insert(it.source);
    if (parsed.weightVar.has_value() && columnExists(session, strutil::trim(*parsed.weightVar)))
      keep.insert(strutil::trim(*parsed.weightVar));
    Datastore* ds = session.datastore();
    const double k = ds == nullptr ? 0 : static_cast<double>(ds->nCols()) + (byVars.empty() ? 1 : 0);
    kDrop = k - static_cast<double>(keep.size());
  }
  // sumcheck: a sum of a byte/int/long source is stored as the smallest integer type holding the
  // sum of the source's absolute values over the sample (fweights counted), as gtools checks it
  // before it collapses.
  std::vector<std::pair<std::string, std::string>> sumTypes;
  const std::string wtype = parsed.weightType.has_value() ? strutil::lower(*parsed.weightType) : "";
  if (sumcheck && (wtype.empty() || wtype[0] == 'f')) {
    std::vector<char> mask;
    if (auto e = sampleMask(session, parsed, &mask)) {
      cleanup();
      return *e;
    }
    std::vector<double> w;
    if (!wtype.empty()) {
      ojson made = dispatch("quietly generate double __piet_gc_w = " + *parsed.weightVar, session);
      if (auto e = firstError(made)) {
        cleanup();
        return *e;
      }
      w = columnDoubles(*session.datastore(), "__piet_gc_w");
      dropColumns(session, {"__piet_gc_w"});
    }
    for (const auto& it : items) {
      if (it.stat != "sum") continue;
      const std::string st = storage::resolveReplaceType(session, it.source);
      if (st != "byte" && st != "int" && st != "long") continue;
      const std::vector<double> x = columnDoubles(*session.datastore(), it.source);
      double total = 0;
      for (size_t r = 0; r < x.size(); ++r)
        if (mask[r] && !std::isnan(x[r])) total += std::fabs(x[r]) * (w.empty() ? 1.0 : w[r]);
      sumTypes.emplace_back(it.target, smallestIntType(total));
    }
  }
  const auto tPrep = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point tColl;
  ojson collapsed;
  eval::OrderedFloatDict rKept;
  if (merge) {
    tmpDta = mintScratchPath(session.workdir(), "gcmerge");
    forgetScratchMint(tmpDta);
    tmpDta = tmpDta.substr(0, tmpDta.size() - 5) + ".dta";
    registerScratchMint(tmpDta);
    ojson e = runLines(session, {"preserve"});
    if (!e.is_null()) {
      cleanup();
      return e;
    }
    collapsed = dispatch(line, session);
    tColl = std::chrono::steady_clock::now();
    std::optional<ojson> failed = firstError(collapsed);
    rKept = session.eval.rValues;
    if (!failed) {
      ojson s = runLines(session, {"quietly save \"" + tmpDta + "\", replace"});
      if (!s.is_null()) failed = s;
    }
    (void)dispatch("restore", session);
    if (failed) {
      cleanup();
      return *failed;
    }
    std::vector<std::string> post;
    if (replace) {
      std::vector<std::string> drop;
      for (const auto& it : items)
        if (columnExists(session, it.target)) drop.push_back(it.target);
      if (haveFreq && columnExists(session, freqName)) drop.push_back(freqName);
      if (!drop.empty()) dropColumns(session, drop);
    }
    post.push_back("quietly merge m:1 " + byJoined + " using \"" + tmpDta +
                   "\", nogenerate keep(master match) noreport");
    std::vector<std::string> targets;
    for (const auto& it : items) targets.push_back(it.target);
    if (haveFreq) targets.push_back(freqName);
    for (const auto& t : targets) post.push_back("quietly replace " + t + " = . if " + touse + " != 1");
    post.push_back("quietly sort " + ord);
    e = runLines(session, post);
    cecon::native_unlink(tmpDta);
    forgetScratchMint(tmpDta);
    cleanup();
    if (!e.is_null()) return e;
  } else {
    collapsed = dispatch(line, session);
    tColl = std::chrono::steady_clock::now();
    if (auto failed = firstError(collapsed)) {
      cleanup();
      return *failed;
    }
    rKept = session.eval.rValues;
    cleanup();
  }
  // The results' storage and labels this file owns.
  std::vector<std::string> fix;
  if (haveFreq) {
    Datastore* ds = session.datastore();
    double hi = 0;
    if (ds != nullptr && ds->has(freqName))
      for (double v : columnDoubles(*ds, freqName))
        if (!std::isnan(v)) hi = std::max(hi, v);
    std::string type;
    if (g) {
      bool other = false;
      for (const auto& it : items)
        other = other || !(it.stat == "count" || it.stat == "freq" || it.stat == "nunique" ||
                           it.stat == "nmissing");
      type = other ? "double" : "long";
    } else {
      type = smallestIntType(hi);
      if (type == "double") type = "long";
    }
    fix.push_back("quietly recast " + type + " " + freqName + ", force");
    fix.push_back("quietly format " + freqName + " %8.0g");
    fix.push_back(std::string("quietly label variable ") + freqName + (g ? " \"(freq) \"" : " \"Frequency\""));
  }
  for (const auto& it : items) {
    if (!columnExists(session, it.target)) continue;
    if (!it.giniOf.empty())
      fix.push_back("quietly label variable " + it.target + " `\"(" + it.giniOf + ") " +
                    it.label0 + "\"'");
    if (missingOpt && it.stat == "nansum") {
      fix.push_back("quietly recast double " + it.target);
      std::string lab;
      for (const VarInfo& v : session.datastore()->varlist())
        if (v.name == it.source) lab = v.label;
      auto vm = session.varMeta.find(it.source);
      if (vm != session.varMeta.end() && vm->second.label.has_value()) lab = *vm->second.label;
      fix.push_back("quietly label variable " + it.target + " `\"(sum) " +
                    (lab.empty() ? it.source : lab) + "\"'");
    }
  }
  for (const auto& [target, type] : sumTypes)
    if (columnExists(session, target)) fix.push_back("quietly recast " + type + " " + target + ", force");
  ojson e = runLines(session, fix);
  if (!e.is_null()) return e;
  // r(): what the collapse left (gcollapse's group counts), then pool's k_drop.
  session.eval.rValues = rKept;
  if (kDrop >= 0) {
    session.eval.rValues.set("k_drop", kDrop);
    eval::declareRPosted(session.eval, flavor, {"k_drop"});
  }
  ojson made = ojson::array();
  for (auto& n : notes) made.push_back(n);
  // The data as they are now (after merge, the original observations with the results).
  ojson last = mutationResult(session, merge ? "gen" : "collapse");
  if (benchmark) {
    // gtools' nine timed steps (vs-stata bank 930ce5464bbad113), each this run's own time for the
    // step that does that work here, rounded to the millisecond as gtools shows it; the steps this
    // build does not take (recasting, dropping variables, a second by() parse) took no time.
    const auto tEnd = std::chrono::steady_clock::now();
    auto secs = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
      const double s = std::round(std::chrono::duration<double>(b - a).count() * 1000.0) / 1000.0;
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%.3f", s);
      std::string t = buf;
      while (!t.empty() && t.back() == '0') t.pop_back();
      if (!t.empty() && t.back() == '.') t.pop_back();
      if (t.rfind("0.", 0) == 0) t.erase(0, 1);
      return t.empty() ? std::string("0") : t;
    };
    const auto none = tParse;
    std::string text = "Parsed by variables, sources, and targets; " + secs(t0, tParse) + " seconds";
    text += "\nRecast source variables to save memory; " + secs(none, none) + " seconds";
    text += "\nDropped superfluous variables; " + secs(none, none) + " seconds";
    text += "\nGenerated additional targets; " + secs(tParse, tPrep) + " seconds";
    text += "\nReady for plugin execution; " + secs(none, none) + " seconds";
    text += "\nParsed by variables; " + secs(none, none) + " seconds";
    text += "\nC plugin runtime; " + secs(tPrep, tColl) + " seconds";
    text += "\nInternal gtools runtime (internals); " + secs(tParse, tColl) + " seconds";
    text += "\nProgram exit executed; " + secs(t0, tEnd) + " seconds";
    made.push_back(displayBlock(text));
  }
  made.push_back(last);
  return made;
}

}  // namespace piet::handlers
