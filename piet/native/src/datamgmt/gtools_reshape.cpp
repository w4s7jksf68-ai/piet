// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// greshape's forms and options beyond reshape's own, each a step around a native reshape line:
//
//   gather vars, values(v) keys(k)   wide -> long with every other variable as the id: each
//                observation becomes one per named variable, in data order, the variable's name
//                (its label under uselabels) in the string k (default _key), its value in v;
//                keys and values last (vs-stata bank f64d55bd562a4d24, 56514bb31425d6cb).
//   spread var, keys(k)              long -> wide with every other variable as the id; the new
//                variables are named after k's values ("_" before a value that is no name) and
//                labelled "#keyvalue# #stublabel#" (191bff2e52ebf07d: _1 _2, "1 Blood pressure").
//   xi(drop)     variables outside the reshape, by() and keys() are dropped first
//                (3a88233dfa6498cd, e62c88f27e3bb054).
//   dropmiss     long/gather: observations whose reshaped values are all missing are dropped
//                (6a246257d01c7a4e: 230 of 240).
//   match(tok)   long/wide: tok marks where the key sits in a stub, as reshape's @ (match(@) is
//                the default, b950e7a89bd4bfb1).
//   prefix(p)    wide/spread: the new variables are p with @ replaced by the key value, or p
//                followed by it (61424101df2436b1: Z_1 Z_2).
//   labelformat  wide/spread: the new variables' labels from #keyvalue#, #stublabel#,
//                #stubname#, #keyname#, #keylabel#, #keyvaluelabel# (c84acbf24569559e).
//   unsorted     the result's order is not promised; announced (2fb85c45094e8f48).
#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/tokenizer.h"
#include "piet/handlers/gtools_aliases.h"
#include "piet/mutation_result.h"
#include "piet/session_state.h"
#include "piet/strutil.h"
#include "column_write_support.h"

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace column_write_detail;

namespace {

ojson rcErr(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

ojson notImplemented(const std::string& what) {
  return ojson(eval::unsupportedCommand("greshape, " + what, std::nullopt, std::nullopt,
                                        "refused:greshape_" + what,
                                        eval::UnsupportedCommandKind::kNotImplemented));
}

const std::set<std::string>& extras() {
  static const std::set<std::string> k = {"values", "uselabels", "xi", "unsorted", "prefix",
                                          "match", "labelformat", "dropmiss"};
  return k;
}

std::string varLabel(SessionState& session, const std::string& name) {
  std::string lab;
  if (Datastore* ds = session.datastore())
    for (const VarInfo& v : ds->varlist())
      if (v.name == name) lab = v.label;
  auto it = session.varMeta.find(name);
  if (it != session.varMeta.end() && it->second.label.has_value()) lab = *it->second.label;
  return lab;
}

std::string compoundQuoted(const std::string& s) { return "`\"" + s + "\"'"; }

std::string numText(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.15g", v);
  return buf;
}

// The distinct values of `key` as reshape names them (numbers as %g, strings as they are), in
// sorted order, with their value-label text.
std::vector<std::pair<std::string, std::string>> keyValues(SessionState& session,
                                                           const std::string& key) {
  std::vector<std::pair<std::string, std::string>> out;
  Datastore* ds = session.datastore();
  if (ds == nullptr || !ds->has(key)) return out;
  if (ds->dtype(key) == "f64") {
    std::set<double> vals;
    for (double v : columnDoubles(*ds, key))
      if (!std::isnan(v)) vals.insert(v);
    auto vl = session.valueLabels.find(key);
    for (double v : vals) {
      std::string lab = numText(v);
      if (vl != session.valueLabels.end() && std::trunc(v) == v) {
        auto it = vl->second.find(static_cast<int>(v));
        if (it != vl->second.end()) lab = it->second;
      }
      out.emplace_back(numText(v), lab);
    }
  } else {
    std::set<std::string> vals;
    for (const auto& s : columnCells(*ds, key))
      if (!s.empty()) vals.insert(s);
    for (const auto& s : vals) out.emplace_back(s, s);
  }
  return out;
}

ojson runLines(SessionState& session, const std::vector<std::string>& lines,
               std::vector<ojson>* keep) {
  for (const auto& l : lines) {
    ojson r = dispatch(l, session);
    if (auto e = firstError(r)) return *e;
    if (keep != nullptr && r.is_array())
      for (const auto& b : r)
        if (b.is_object() && b.value("type", std::string()) != "echo") keep->push_back(b);
  }
  return ojson();
}

std::string joinWords(const std::vector<std::string>& v) {
  std::string out;
  for (const auto& w : v) out += (out.empty() ? "" : " ") + w;
  return out;
}

}  // namespace

bool greshapeNeedsExtras(const eval::ParsedCommand& parsed) {
  if (!parsed.varlist.empty()) {
    const std::string sub = strutil::lower(parsed.varlist[0]);
    if (sub == "gather" || sub == "spread") return true;
  }
  for (const auto& kv : parsed.opts)
    if (extras().count(kv.first) != 0) return true;
  return false;
}

ojson runGreshapeExtras(const eval::ParsedCommand& parsed, SessionState& session) {
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  if (parsed.varlist.empty()) return rcErr("invalid syntax", 198);
  const std::string sub = strutil::lower(parsed.varlist[0]);
  std::vector<std::string> words(parsed.varlist.begin() + 1, parsed.varlist.end());
  std::string by, keys, values, prefix, match, labelFormat = "#keyvalue# #stublabel#";
  std::optional<std::string> uselabels;
  bool string = false, dropmiss = false, unsorted = false, xiDrop = false;
  std::vector<std::string> nativeExtra;
  for (const auto& kv : parsed.opts) {
    const std::string& k = kv.first;
    const std::string v = kv.second.isBool ? std::string() : strutil::trim(kv.second.strValue);
    if (k == "i") by = v;
    else if (k == "j") keys = v;
    else if (k == "values") values = v;
    else if (k == "uselabels") uselabels = v;
    else if (k == "string") string = true;
    else if (k == "dropmiss") dropmiss = true;
    else if (k == "unsorted") unsorted = true;
    else if (k == "prefix") prefix = v;
    else if (k == "match") match = v;
    else if (k == "labelformat") labelFormat = v;
    else if (k == "xi") {
      if (strutil::lower(v) != "drop") return rcErr("xi() must be xi(drop)", 198);
      xiDrop = true;
    } else if (k == "favor") {
      nativeExtra.push_back("favor(" + v + ")");
    }
  }
  if (labelFormat.size() >= 2 && labelFormat.front() == '"' && labelFormat.back() == '"')
    labelFormat = labelFormat.substr(1, labelFormat.size() - 2);
  if (!match.empty() && match != "@") {
    if (strutil::lower(match) == "regex") return notImplemented("match(regex)");
    for (auto& w : words) {
      for (size_t p = w.find(match); p != std::string::npos; p = w.find(match, p + 1))
        w.replace(p, match.size(), "@");
    }
  }
  std::vector<ojson> shown;
  if (unsorted)
    shown.push_back(displayBlock("(note: reshape left unsorted; original order not preserved)"));
  Datastore* ds = session.datastore();
  const std::vector<std::string> allVars = ds->names();
  auto stripAt = [](std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '@'), s.end());
    return s;
  };

  if (sub == "long") {
    if (by.empty()) return rcErr("by() (i()) required", 198);
    if (keys.empty()) keys = "_j";
    std::vector<std::string> pre;
    if (xiDrop) {
      std::vector<std::string> keep = splitWs(by);
      for (const auto& w : words) keep.push_back(w.find('@') != std::string::npos ? [&] {
        std::string p = w;
        p.replace(p.find('@'), 1, "*");
        return p;
      }() : w + "*");
      pre.push_back("keep " + joinWords(keep));
    }
    // Each stub keeps the display format of its first wide variable (bpwide's bp_before %9.0g).
    std::vector<std::pair<std::string, std::string>> stubFormats;
    for (const auto& w : words) {
      const std::string pat = w.find('@') != std::string::npos ? w.substr(0, w.find('@')) : w;
      for (const VarInfo& v : ds->varlist())
        if (v.name.rfind(pat, 0) == 0 && v.name != pat) {
          stubFormats.emplace_back(stripAt(w), session.displayFormat(v));
          break;
        }
    }
    std::string line = "reshape long " + joinWords(words) + ", i(" + by + ") j(" + keys + ")";
    if (string) line += " string";
    for (const auto& e : nativeExtra) line += " " + e;
    pre.push_back(line);
    ojson e = runLines(session, pre, &shown);
    if (!e.is_null()) return e;
    for (const auto& [stub, fmt] : stubFormats) {
      e = runLines(session, {"quietly format " + stub + " " + fmt}, nullptr);
      if (!e.is_null()) return e;
    }
    if (dropmiss) {
      std::string cond;
      for (const auto& w : words) cond += (cond.empty() ? "" : " & ") + std::string("missing(") + stripAt(w) + ")";
      e = runLines(session, {"quietly drop if " + cond}, nullptr);
      if (!e.is_null()) return e;
    }
    shown.push_back(mutationResult(session, "reshape"));
    ojson arr = ojson::array();
    for (auto& b : shown) arr.push_back(b);
    return arr;
  }

  if (sub == "wide" || sub == "spread") {
    std::vector<std::string> stubs = words;
    std::vector<std::string> keyVars = splitWs(keys);
    if (keyVars.size() != 1) {
      if (keyVars.empty()) return rcErr("keys() (j()) required", 198);
      return notImplemented("keys() with several variables");
    }
    const std::string key = keyVars[0];
    if (!columnExists(session, key)) return rcErr("variable " + key + " not found", 111);
    std::vector<std::string> stubVars;
    if (sub == "spread") {
      if (auto e = resolveVars(session, stubs, &stubVars)) return *e;
      if (stubVars.size() != 1) return notImplemented("spread of several variables");
      stubs = stubVars;
      // Every other variable is the id.
      std::vector<std::string> others;
      for (const auto& v : allVars)
        if (v != key && std::find(stubs.begin(), stubs.end(), v) == stubs.end()) others.push_back(v);
      if (!by.empty()) {
        std::vector<std::string> given;
        if (auto e = resolveVars(session, splitWs(by), &given)) return *e;
        if (!xiDrop && std::set<std::string>(given.begin(), given.end()) !=
                           std::set<std::string>(others.begin(), others.end()))
          return rcErr("by() must name every variable outside the reshape", 198);
        others = given;
      }
      by = joinWords(others);
    } else if (by.empty()) {
      return rcErr("by() (i()) required", 198);
    }
    const auto vals = keyValues(session, key);
    const bool keyIsString = ds->dtype(key) != "f64";
    std::vector<std::string> prefixes = splitWs(prefix);
    if (!prefixes.empty() && prefixes.size() != stubs.size())
      return rcErr("prefix() needs one name per stub", 198);
    std::vector<std::string> stubLabels;
    for (const auto& s : stubs) stubLabels.push_back(varLabel(session, stripAt(s)));
    const std::string keyLabel = varLabel(session, key);
    std::vector<std::string> pre;
    if (xiDrop) {
      std::vector<std::string> keep = splitWs(by);
      keep.push_back(key);
      for (const auto& s : stubs) keep.push_back(stripAt(s));
      pre.push_back("keep " + joinWords(keep));
    }
    std::string line = "reshape wide " + joinWords(stubs) + ", i(" + by + ") j(" + key + ")";
    if (string || keyIsString) line += " string";
    for (const auto& e : nativeExtra) line += " " + e;
    pre.push_back(line);
    ojson e = runLines(session, pre, &shown);
    if (!e.is_null()) return e;
    std::vector<std::string> post, newNames;
    for (size_t si = 0; si < stubs.size(); ++si) {
      const std::string& s = stubs[si];
      for (const auto& [val, valLab] : vals) {
        std::string made = s.find('@') != std::string::npos ? [&] {
          std::string t = s;
          t.replace(t.find('@'), 1, val);
          return t;
        }() : s + val;
        std::string name = made;
        if (sub == "spread" && prefixes.empty())
          name = strutil::isValidStataIdentifier(val) ? val : "_" + val;
        if (!prefixes.empty()) {
          const std::string& p = prefixes[si];
          name = p.find('@') != std::string::npos ? [&] {
            std::string t = p;
            t.replace(t.find('@'), 1, val);
            return t;
          }() : p + val;
        }
        if (name != made) post.push_back("rename " + made + " " + name);
        std::string lab = labelFormat;
        auto rep = [&](const std::string& tok, const std::string& with) {
          for (size_t p = lab.find(tok); p != std::string::npos; p = lab.find(tok, p + with.size()))
            lab.replace(p, tok.size(), with);
        };
        rep("#keyvalue#", val);
        rep("#stublabel#", stubLabels[si].empty() ? stripAt(s) : stubLabels[si]);
        rep("#stubname#", stripAt(s));
        rep("#keyname#", key);
        rep("#keylabel#", keyLabel.empty() ? key : keyLabel);
        rep("#keyvaluelabel#", valLab);
        post.push_back("label variable " + name + " " + compoundQuoted(lab));
        newNames.push_back(name);
      }
    }
    e = runLines(session, post, nullptr);
    if (!e.is_null()) return e;
    std::string note = "(note: keys = " + joinWords(newNames) + ")";
    shown.insert(shown.begin() + (unsorted ? 1 : 0), displayBlock(note));
    shown.push_back(mutationResult(session, "reshape"));
    ojson arr = ojson::array();
    for (auto& b : shown) arr.push_back(b);
    return arr;
  }

  if (sub == "gather") {
    std::vector<std::string> vars;
    if (auto e = resolveVars(session, words, &vars)) return *e;
    if (vars.empty()) return rcErr("varlist required", 100);
    if (values.empty()) return rcErr("option values() required", 198);
    if (keys.empty()) keys = "_key";
    if (columnExists(session, values) || columnExists(session, keys))
      return rcErr("variable " + (columnExists(session, values) ? values : keys) + " already defined", 110);
    std::vector<std::string> others;
    for (const auto& v : allVars)
      if (std::find(vars.begin(), vars.end(), v) == vars.end()) others.push_back(v);
    std::vector<std::string> pre;
    if (!by.empty()) {
      std::vector<std::string> given;
      if (auto e = resolveVars(session, splitWs(by), &given)) return *e;
      if (!xiDrop && std::set<std::string>(given.begin(), given.end()) !=
                         std::set<std::string>(others.begin(), others.end()))
        return rcErr("by() must name every variable outside the reshape", 198);
      if (xiDrop) {
        std::vector<std::string> keep = given;
        for (const auto& v : vars) keep.push_back(v);
        pre.push_back("keep " + joinWords(keep));
      }
    }
    // The key text of each variable: its name, or its label under uselabels.
    std::set<std::string> labelled;
    if (uselabels.has_value()) {
      std::vector<std::string> lv;
      if (!uselabels->empty()) {
        if (auto e = resolveVars(session, splitWs(*uselabels), &lv)) return *e;
      } else {
        lv = vars;
      }
      labelled.insert(lv.begin(), lv.end());
    }
    std::vector<std::string> text;
    size_t width = 1;
    for (const auto& v : vars) {
      std::string t = v;
      if (labelled.count(v)) {
        const std::string l = varLabel(session, v);
        if (!l.empty()) t = l;
      }
      width = std::max(width, t.size());
      text.push_back(t);
    }
    const std::string ord = "__gr_ord", stub = "__gr_v", kj = "__gr_k";  // reshape sees no __piet_ name
    pre.push_back("quietly generate double " + ord + " = _n");
    for (size_t i = 0; i < vars.size(); ++i)
      pre.push_back("quietly rename " + vars[i] + " " + stub + std::to_string(i + 1));
    pre.push_back("quietly reshape long " + stub + ", i(" + ord + ") j(" + kj + ")");
    pre.push_back("quietly generate str" + std::to_string(width) + " " + keys + " = \"\"");
    for (size_t i = 0; i < text.size(); ++i)
      pre.push_back("quietly replace " + keys + " = " + compoundQuoted(text[i]) + " if " + kj + " == " +
                    std::to_string(i + 1));
    pre.push_back("quietly rename " + stub + " " + values);
    for (const VarInfo& v : ds->varlist())
      if (v.name == vars[0]) pre.push_back("quietly format " + values + " " + session.displayFormat(v));
    pre.push_back("quietly label variable " + values + " \"\"");
    pre.push_back("quietly drop " + kj + " " + ord);
    if (dropmiss) pre.push_back("quietly drop if missing(" + values + ")");
    pre.push_back("quietly order " + keys + " " + values + ", last");
    ojson e = runLines(session, pre, nullptr);
    if (!e.is_null()) return e;
    shown.insert(shown.begin(), displayBlock("(note: key = " + joinWords(vars) + ")"));
    shown.push_back(mutationResult(session, "reshape"));
    ojson arr = ojson::array();
    for (auto& b : shown) arr.push_back(b);
    return arr;
  }
  return rcErr("Unknown subcommand '" + parsed.varlist[0] + "'; supported: long or gather, wide or spread", 198);
}

}  // namespace piet::handlers
