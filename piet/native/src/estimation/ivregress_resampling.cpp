// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// `ivregress ..., vce(bootstrap[, options])`: ivregress hands the replication VCE to
// the bootstrap prefix before fitting anything itself (its _vce_parserun step), as
// `bootstrap _b, <options>: ivregress <the line without vce()>`; e(cmdline) is then
// the line as typed and e(command) the line the prefix ran (vs-stata bank 298e66b0
// `ivregress 2sls price weight (mpg = length turn), vce(bootstrap, reps(10))` after
// `set seed 20261110`: e(V)[1,1] 1.545777990916eX+015, e(N_reps) 10).
// vce(jackknife[, options]) goes to the jackknife prefix the same way, `jackknife
// _b, <options>: ivregress ...` (bank eff1ffaf `ivregress 2sls price weight (mpg =
// length turn), vce(jackknife)`: e(N_reps) 74, e(df_r) 73, F(2, 73) 2.0723297).
#include <cctype>
#include <optional>
#include <string>
#include <vector>

#include "estimation_internal.h"
#include "piet/handlers/estimation.h"
#include "piet/eval/tokenizer.h"
#include "piet/handlers/resampling.h"
#include "piet/session_state.h"
#include "piet/strutil.h"
#include "vendor/nlohmann/json.hpp"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;

namespace {

// The words of s split on blanks and commas.
std::vector<std::string> wordsOf(const std::string& s) {
  std::vector<std::string> w;
  std::string cur;
  for (char c : s) {
    if (std::isspace(static_cast<unsigned char>(c)) || c == ',') {
      if (!cur.empty()) w.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) w.push_back(cur);
  return w;
}

// vce(bootstrap[, options]) / vce(jackknife[, options]): the type word stands alone
// before the comma, spelled as _vce_parserun's unabVCEtype admits it -- BOOTstrap or
// BStrap for bootstrap; JACKknife, JACKNife or JKnife for jackknife (capitals: the
// shortest abbreviation). *opts receives what follows the comma.
bool isResampleVce(const std::string& raw, const std::string& method, std::string* opts) {
  const size_t comma = raw.find(',');
  const std::vector<std::string> w = wordsOf(raw.substr(0, comma));
  if (w.size() != 1) return false;
  const std::string t = strutil::lower(w[0]);
  auto abbrev = [&t](const char* full, size_t minLen) {
    const std::string f(full);
    return t.size() >= minLen && t.size() <= f.size() && f.compare(0, t.size(), t) == 0;
  };
  const bool hit = method == "bootstrap"
                       ? abbrev("bootstrap", 4) || abbrev("bstrap", 2)
                       : abbrev("jackknife", 4) || abbrev("jacknife", 5) || abbrev("jknife", 2);
  if (!hit) return false;
  *opts = comma == std::string::npos ? std::string() : strutil::trim(raw.substr(comma + 1));
  return true;
}

// The command line without its vce(...) option, the rest as typed; a comma left
// with no option after it goes too.
std::string dropVceOption(const std::string& line) {
  int depth = 0;
  bool inOpts = false;
  size_t comma = std::string::npos;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == '"') {
      const size_t q = line.find('"', i + 1);
      if (q == std::string::npos) break;
      i = q;
      continue;
    }
    if (c == '(' || c == '[') ++depth;
    else if ((c == ')' || c == ']') && depth > 0) --depth;
    else if (c == ',' && depth == 0 && !inOpts) {
      inOpts = true;
      comma = i;
    } else if (inOpts && depth == 0 && std::isalpha(static_cast<unsigned char>(c)) &&
               (i == 0 || !std::isalnum(static_cast<unsigned char>(line[i - 1])))) {
      size_t e = i;
      while (e < line.size() && (std::isalnum(static_cast<unsigned char>(line[e])) || line[e] == '_')) ++e;
      size_t p = e;
      while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
      if (strutil::lower(line.substr(i, e - i)) == "vce" && p < line.size() && line[p] == '(') {
        int d = 0;
        size_t r = p;
        for (; r < line.size(); ++r) {
          if (line[r] == '(') ++d;
          else if (line[r] == ')' && --d == 0) break;
        }
        std::string out = line.substr(0, i) + (r < line.size() ? line.substr(r + 1) : std::string());
        // a bare trailing comma (no option left) is not part of the command
        const std::string afterComma = strutil::trim(out.substr(comma + 1));
        if (afterComma.empty()) out = out.substr(0, comma);
        return strutil::trim(out);
      }
      i = e - 1;
    }
  }
  return strutil::trim(line);
}

// The line with its if expression in parentheses, `if (exp)`: the command the
// vce() form hands a prefix (bank 97b5e597 `regress ... if !missing(industry),
// vce(jackknife, cluster(industry))`: e(command) `regress ... if (!missing(industry))`).
std::string parenthesizeIf(const std::string& line) {
  const long long comma = eval::findUnquotedComma(line);
  const std::string head = comma >= 0 ? line.substr(0, static_cast<size_t>(comma)) : line;
  const std::string tail = comma >= 0 ? line.substr(static_cast<size_t>(comma)) : std::string();
  const std::vector<bool> quoted = eval::quotedSpanMask(head);
  auto wordAt = [&](size_t i, const char* w) {
    const size_t n = std::char_traits<char>::length(w);
    return head.compare(i, n, w) == 0 && i > 0 && std::isspace(static_cast<unsigned char>(head[i - 1])) &&
           (i + n == head.size() || std::isspace(static_cast<unsigned char>(head[i + n])));
  };
  int depth = 0;
  size_t start = std::string::npos, end = head.size();
  for (size_t i = 0; i < head.size(); ++i) {
    if (i < quoted.size() && quoted[i]) continue;
    const char c = head[i];
    if (c == '(' || c == '[') {
      if (start != std::string::npos && depth == 0 && c == '[' && std::isspace(static_cast<unsigned char>(head[i - 1]))) {
        end = i;
        break;
      }
      ++depth;
    } else if ((c == ')' || c == ']') && depth > 0) {
      --depth;
    } else if (depth == 0 && start == std::string::npos && wordAt(i, "if")) {
      start = i + 2;
    } else if (depth == 0 && start != std::string::npos && wordAt(i, "in")) {
      end = i;
      break;
    }
  }
  if (start == std::string::npos) return line;
  const std::string exp = strutil::trim(head.substr(start, end - start));
  if (exp.empty()) return line;
  const std::string rest = strutil::trim(head.substr(end));
  return strutil::trim(head.substr(0, start)) + " (" + exp + ")" + (rest.empty() ? "" : " " + rest) + tail;
}

}  // namespace

std::optional<ojson> ivregressVceBootstrapM4b(const eval::ParsedCommand& parsed,
                                              SessionState& session) {
  std::string opts;
  std::string method;
  for (const auto& [k, v] : parsed.opts) {
    if ((k != "vce" && k != "vcov") || v.isBool) continue;
    if (isResampleVce(v.strValue, "bootstrap", &opts)) method = "bootstrap";
    else if (isResampleVce(v.strValue, "jackknife", &opts)) method = "jackknife";
  }
  if (method.empty()) return std::nullopt;
  const std::string typed = strutil::trim(session.leafCmdExpanded);
  if (typed.empty()) return std::nullopt;
  const std::string inner =
      method == "jackknife" ? parenthesizeIf(dropVceOption(typed)) : dropVceOption(typed);
  ojson out = runResample(method, "", "_b", opts, inner, session);
  bool failed = false;
  if (out.is_object()) failed = out.value("type", std::string()) == "error";
  if (out.is_array())
    for (const auto& b : out)
      failed = failed || (b.is_object() && b.value("type", std::string()) == "error");
  if (!failed) {
    session.eval.setEString("cmdline", typed);
    session.noteEOnFit("cmdline");
    // e(seed) repeats e(rngstate) (the vce() form posts both; bank 298e66b0)
    if (method == "bootstrap") {
      session.eval.setEString("seed", session.eval.eStrings.get("rngstate", std::string()));
      session.noteEOnFit("seed");
    }
  }
  return out;
}

}  // namespace piet::handlers
