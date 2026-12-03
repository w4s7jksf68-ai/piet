// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// gtools' `gstats` sub-commands that compute here rather than forward to a native command:
// `summarize` with weights, by() or `in`; `winsor` with weights or by(); `transform` and its
// aliases `moving` and `range`; and gegen's moving_/range_/cumsum/shift functions, which gtools
// itself hands to `gstats transform`.
//
// THE SAMPLE. Rows in if/in; with a weight, rows whose weight is missing or zero leave it, and so
// do negative ones except under iweights (gtools marks the sample with the weight, which is
// Stata's `mark` rule: a negative aweight/fweight/pweight is r(402), a fractional fweight r(401)).
// Groups are the by() keys, sorted, missing keys kept as their own groups (gstats' default
// `missing`; under `nomissing` a row with a missing key leaves the sample); rows keep their data
// order inside a group.
//
// THE NUMBERS. One set of weighted moments for every place they appear, the one gstats sum
// reports (vs-stata bank 26c680b8d972df2e aweights, 8a212f6f6345280b fweights, 576cf76c30e082ec
// iweights, 238cb7c40c06a74f pweights):
//   W = sum of weights, mean = sum(w x) / W, S = sum(w (x - mean)^2);
//   fweights, iweights and pweights count each row W/n times: N = W, sum = sum(w x),
//   variance S / (W - 1); aweights are rescaled to sum to n: N = n, sum = mean * n,
//   variance S / W * n / (n - 1); unweighted is w = 1.
//   skewness and kurtosis are the third and fourth central moments over the second's 1.5th
//   and 2nd power, all three divided by W.
// Percentiles follow summarize's rule: with the cumulative weight C_i of the sorted values and
// P = W p / 100, the first value whose C_i exceeds P, or the average of it and the next one when
// C_i equals P exactly. The four smallest and largest are order statistics of the data with each
// row counted w times (gstats prints them as "(weighted)").
#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/pyvalue.h"
#include "piet/eval/session.h"
#include "piet/eval/tokenizer.h"
#include "piet/loops.h"
#include "piet/mutation_result.h"
#include "piet/session_state.h"
#include "piet/stata_format.h"
#include "piet/storage_type.h"
#include "piet/strutil.h"
#include "column_write_support.h"
#include "gtools_internal.h"

namespace piet::handlers::gtools_detail {

using namespace column_write_detail;

namespace {

const double kMiss = std::numeric_limits<double>::quiet_NaN();

ojson rcErr(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

std::string lowerStr(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A Stata number as display would print it in a label or a group header.
std::string numText(double v) {
  if (std::isnan(v)) return ".";
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.15g", v);
  return buf;
}

std::string wkindOf(const eval::ParsedCommand& parsed) {
  if (!parsed.weightVar.has_value() || strutil::trim(*parsed.weightVar).empty()) return "";
  const std::string wt = lowerStr(parsed.weightType.value_or("aweight"));
  if (wt == "fw" || wt == "fweight" || wt == "frequency") return "fw";
  if (wt == "iw" || wt == "iweight") return "iw";
  if (wt == "pw" || wt == "pweight") return "pw";
  return "aw";
}

}  // namespace

// ---------------------------------------------------------------------------
// The sample and its groups.
// ---------------------------------------------------------------------------

std::optional<ojson> gtBuildSample(SessionState& session, const eval::ParsedCommand& parsed,
                                   const std::vector<std::string>& byVars, GtSample* out) {
  Datastore* ds = session.datastore();
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  out->n = ds->nRows();
  out->byVars = byVars;
  for (const auto& b : byVars)
    if (!ds->has(b)) return rcErr("variable " + b + " not found", 111);
  std::vector<char> mask;
  if (auto e = sampleMask(session, parsed, &mask)) return e;
  out->wkind = wkindOf(parsed);
  out->w.assign(static_cast<size_t>(out->n), 1.0);
  if (!out->wkind.empty()) {
    const std::string tmp = "__piet_gs_wgt";
    dropColumns(session, {tmp});
    ojson made = dispatch("quietly generate double " + tmp + " = " + *parsed.weightVar, session);
    if (auto e = firstError(made)) {
      dropColumns(session, {tmp});
      return *e;
    }
    ds = session.datastore();
    if (ds == nullptr || !ds->has(tmp)) return rcErr("could not evaluate the weight", 198);
    out->w = columnDoubles(*ds, tmp);
    dropColumns(session, {tmp});
    for (int64_t i = 0; i < out->n; ++i) {
      const size_t r = static_cast<size_t>(i);
      if (!mask[r]) continue;
      const double w = out->w[r];
      if (std::isnan(w) || w == 0.0) {
        mask[r] = 0;
        continue;
      }
      if (w < 0.0 && out->wkind != "iw") return rcErr("negative weights encountered", 402);
      if (out->wkind == "fw" && std::trunc(w) != w)
        return rcErr("may not use noninteger frequency weights", 401);
    }
  }
  ds = session.datastore();
  std::vector<KeyCol> keys;
  for (const auto& b : byVars) keys.push_back(readKeyCol(*ds, b));
  // nomissing: a row missing in any by() variable (an empty string for a string one) leaves the
  // sample, so missing keys form no group.
  bool noMissing = false;
  for (const auto& kv : parsed.opts) noMissing = noMissing || kv.first == "nomissing";
  if (noMissing)
    for (size_t r = 0; r < mask.size(); ++r)
      for (const auto& k : keys)
        if (mask[r] && keyMissing(k, r)) mask[r] = 0;
  std::vector<size_t> rows;
  for (int64_t i = 0; i < out->n; ++i)
    if (mask[static_cast<size_t>(i)]) rows.push_back(static_cast<size_t>(i));
  out->use = std::move(mask);
  std::stable_sort(rows.begin(), rows.end(),
                   [&](size_t a, size_t b) { return keysCompare(keys, a, b) < 0; });
  out->groups.clear();
  out->groupOf.assign(static_cast<size_t>(out->n), -1);
  for (size_t k = 0; k < rows.size(); ++k) {
    if (k == 0 || keysCompare(keys, rows[k - 1], rows[k]) != 0) out->groups.emplace_back();
    out->groups.back().push_back(rows[k]);
    out->groupOf[rows[k]] = static_cast<int>(out->groups.size()) - 1;
  }
  // Rows inside a group in data order (the stable sort kept it).
  out->groupText.clear();
  for (const auto& g : out->groups) {
    std::string text;
    for (size_t j = 0; j < byVars.size(); ++j) {
      const KeyCol& k = keys[j];
      std::string v;
      if (k.isString) {
        v = k.str[g.front()];
      } else {
        const double x = k.num[g.front()];
        v = numText(x);
        auto vl = session.valueLabels.find(byVars[j]);
        if (!std::isnan(x) && vl != session.valueLabels.end() && std::trunc(x) == x) {
          auto it = vl->second.find(static_cast<int>(x));
          if (it != vl->second.end()) v = it->second;
        }
      }
      text += (text.empty() ? "" : ", ") + byVars[j] + " = " + v;
    }
    out->groupText.push_back(text);
  }
  return std::nullopt;
}

void gtPublishGroupSizes(SessionState& session, const GtSample& s) {
  double lo = 0.0, hi = 0.0;
  for (const auto& g : s.groups) {
    const double n = static_cast<double>(g.size());
    lo = lo == 0.0 ? n : std::min(lo, n);
    hi = std::max(hi, n);
  }
  session.eval.rValues.set("J", static_cast<double>(s.groups.size()));
  session.eval.rValues.set("minJ", lo);
  session.eval.rValues.set("maxJ", hi);
}

// ---------------------------------------------------------------------------
// Weighted statistics.
// ---------------------------------------------------------------------------

namespace {

struct WObs {
  double x;
  double w;
};

// summarize's percentile rule over values sorted ascending (see the file header).
double quantileSorted(const std::vector<WObs>& v, double p) {
  if (v.empty()) return kMiss;
  double total = 0.0;
  for (const auto& o : v) total += o.w;
  const double target = total * p / 100.0;
  double cum = 0.0;
  for (size_t i = 0; i < v.size(); ++i) {
    cum += v[i].w;
    if (cum > target) return v[i].x;
    if (cum == target) return i + 1 < v.size() ? (v[i].x + v[i + 1].x) / 2.0 : v[i].x;
  }
  return v.back().x;
}

struct Moments {
  double n = 0, W = 0, mean = kMiss, S = 0, m3 = 0, m4 = 0;
};

Moments momentsOf(const std::vector<WObs>& v) {
  Moments m;
  m.n = static_cast<double>(v.size());
  double swx = 0.0;
  for (const auto& o : v) {
    m.W += o.w;
    swx += o.w * o.x;
  }
  if (v.empty() || m.W == 0.0) return m;
  m.mean = swx / m.W;
  for (const auto& o : v) {
    const double d = o.x - m.mean;
    m.S += o.w * d * d;
    m.m3 += o.w * d * d * d;
    m.m4 += o.w * d * d * d * d;
  }
  return m;
}

double varianceOf(const Moments& m, const std::string& wkind) {
  if (m.n == 0) return kMiss;
  if (wkind == "aw") return m.n > 1 ? m.S / m.W * m.n / (m.n - 1.0) : kMiss;
  return m.W > 1.0 ? m.S / (m.W - 1.0) : kMiss;
}

}  // namespace

// The statistic `stat` of one group's values `all` (missing kept, for first/last/nmissing),
// with weights `w` (same length; all 1 unweighted). gcollapse's names.
double gtStatistic(const std::string& stat, const std::vector<double>& all,
                   const std::vector<double>& w, const std::string& wkind, bool* known) {
  *known = true;
  std::vector<WObs> v;
  double nmiss = 0.0;
  for (size_t i = 0; i < all.size(); ++i) {
    if (std::isnan(all[i])) nmiss += 1.0;
    else v.push_back({all[i], w.empty() ? 1.0 : w[i]});
  }
  const Moments m = momentsOf(v);
  auto sorted = [&]() {
    std::vector<WObs> s = v;
    std::stable_sort(s.begin(), s.end(), [](const WObs& a, const WObs& b) { return a.x < b.x; });
    return s;
  };
  static const std::regex rePct(R"(^p([0-9]+(\.[0-9]+)?)$)");
  static const std::regex reSel(R"(^(raw)?select(-?)([0-9]+)$)");
  std::smatch sm;
  if (stat == "mean") return m.mean;
  if (stat == "count") return wkind == "aw" || wkind.empty() ? m.n : m.W;
  if (stat == "nmissing") return nmiss;
  if (stat == "sum" || stat == "nansum") {
    if (v.empty()) return stat == "sum" ? 0.0 : kMiss;
    double s = 0.0;
    for (const auto& o : v) s += o.w * o.x;
    return wkind == "aw" ? m.mean * m.n : s;
  }
  if (stat == "rawsum" || stat == "rawnansum") {
    if (v.empty()) return stat == "rawsum" ? 0.0 : kMiss;
    double s = 0.0;
    for (const auto& o : v) s += o.x;
    return s;
  }
  if (stat == "median") return quantileSorted(sorted(), 50.0);
  if (std::regex_match(stat, sm, rePct)) {
    const double p = std::stod(sm.str(1));
    if (p <= 0.0 || p >= 100.0) {
      *known = false;
      return kMiss;
    }
    return quantileSorted(sorted(), p);
  }
  if (stat == "iqr") {
    const auto s = sorted();
    return quantileSorted(s, 75.0) - quantileSorted(s, 25.0);
  }
  if (stat == "variance") return varianceOf(m, wkind);
  if (stat == "sd") return std::sqrt(varianceOf(m, wkind));
  if (stat == "cv") return std::sqrt(varianceOf(m, wkind)) / m.mean;
  if (stat == "semean") {
    const double n = wkind == "aw" || wkind.empty() ? m.n : m.W;
    return std::sqrt(varianceOf(m, wkind)) / std::sqrt(n);
  }
  if (stat == "sepoisson") {
    const double n = wkind == "aw" || wkind.empty() ? m.n : m.W;
    return m.mean < 0 ? kMiss : std::sqrt(m.mean / n);
  }
  if (stat == "sebinomial") {
    for (const auto& o : v)
      if (o.x != 0.0 && o.x != 1.0) return kMiss;
    const double n = wkind == "aw" || wkind.empty() ? m.n : m.W;
    return std::sqrt(m.mean * (1.0 - m.mean) / n);
  }
  if (stat == "skewness") return m.S > 0 ? (m.m3 / m.W) / std::pow(m.S / m.W, 1.5) : kMiss;
  if (stat == "kurtosis") return m.S > 0 ? (m.m4 / m.W) / std::pow(m.S / m.W, 2.0) : kMiss;
  if (stat == "geomean") {
    if (v.empty()) return kMiss;
    double sl = 0.0, sw = 0.0;
    for (const auto& o : v) {
      if (o.x < 0.0) return kMiss;
      sl += o.w * std::log(o.x);
      sw += o.w;
    }
    return std::exp(sl / sw);
  }
  if (stat == "max" || stat == "min" || stat == "range") {
    if (v.empty()) return kMiss;
    double lo = v[0].x, hi = v[0].x;
    for (const auto& o : v) {
      lo = std::min(lo, o.x);
      hi = std::max(hi, o.x);
    }
    return stat == "max" ? hi : stat == "min" ? lo : hi - lo;
  }
  if (stat == "gini" || stat == "gini|dropneg" || stat == "gini|keepneg") {
    // gtools' Gini, 1 - 2B with B the trapezoid area under the Lorenz curve of the sorted values:
    // with W_i the cumulative weight, sum over values of x_i (W_i^2 - W_{i-1}^2), over
    // W_n sum(w x), less 1 (unweighted: 2 sum(i x_i) / (n sum x) - (n + 1) / n). A negative
    // value counts as zero income (it adds its weight but nothing else); dropneg leaves it out;
    // keepneg uses it as it is. A zero total is missing.
    auto s = sorted();
    const bool drop = stat == "gini|dropneg", keep = stat == "gini|keepneg";
    double W = 0.0, vsum = 0.0, ivsum = 0.0;
    size_t used = 0;
    for (const auto& o : s) {
      if (o.x < 0 && !keep) {
        if (!drop) W += o.w;
        continue;
      }
      ++used;
      const double before = W;
      W += o.w;
      vsum += o.x * o.w;
      ivsum += o.x * (W * W - before * before);
    }
    if (used == 0 || vsum == 0.0 || W == 0.0) return kMiss;
    return ivsum / (W * vsum) - 1.0;
  }
  if (stat == "first") return all.empty() ? kMiss : all.front();
  if (stat == "last") return all.empty() ? kMiss : all.back();
  if (stat == "firstnm") return v.empty() ? kMiss : v.front().x;
  if (stat == "lastnm") return v.empty() ? kMiss : v.back().x;
  if (std::regex_match(stat, sm, reSel)) {
    const bool raw = !sm.str(1).empty();
    const bool fromTop = sm.str(2) == "-";
    const double k = std::stod(sm.str(3));
    if (k < 1.0) {
      *known = false;
      return kMiss;
    }
    auto s = sorted();
    if (fromTop) std::reverse(s.begin(), s.end());
    double cum = 0.0;
    for (const auto& o : s) {
      cum += raw ? 1.0 : o.w;
      if (cum >= k) return o.x;
    }
    return kMiss;
  }
  *known = false;
  return kMiss;
}

// ---------------------------------------------------------------------------
// gstats summarize with weights, by() or in.
// ---------------------------------------------------------------------------

namespace {

struct SumOut {
  std::map<std::string, double> stats;  // summarize block keys
  double smallest[4] = {kMiss, kMiss, kMiss, kMiss};
  double largest[4] = {kMiss, kMiss, kMiss, kMiss};
};

SumOut summarizeGroup(const std::vector<double>& x, const std::vector<double>& w,
                      const std::string& wkind) {
  SumOut o;
  std::vector<WObs> v;
  for (size_t i = 0; i < x.size(); ++i)
    if (!std::isnan(x[i])) v.push_back({x[i], w[i]});
  std::stable_sort(v.begin(), v.end(), [](const WObs& a, const WObs& b) { return a.x < b.x; });
  const Moments m = momentsOf(v);
  const bool aw = wkind == "aw";
  const double N = aw || wkind.empty() ? m.n : m.W;
  double swx = 0.0;
  for (const auto& e : v) swx += e.w * e.x;
  o.stats["N"] = N;
  o.stats["sum_w"] = m.W;
  o.stats["sum"] = v.empty() ? 0.0 : (aw ? m.mean * m.n : swx);
  o.stats["mean"] = m.mean;
  const double var = varianceOf(m, wkind);
  o.stats["Var"] = var;
  o.stats["sd"] = std::sqrt(var);
  o.stats["min"] = v.empty() ? kMiss : v.front().x;
  o.stats["max"] = v.empty() ? kMiss : v.back().x;
  for (int p : {1, 5, 10, 25, 50, 75, 90, 95, 99})
    o.stats["p" + std::to_string(p)] = quantileSorted(v, static_cast<double>(p));
  o.stats["skewness"] = m.S > 0 ? (m.m3 / m.W) / std::pow(m.S / m.W, 1.5) : kMiss;
  o.stats["kurtosis"] = m.S > 0 ? (m.m4 / m.W) / std::pow(m.S / m.W, 2.0) : kMiss;
  for (int k = 1; k <= 4; ++k) {
    double cum = 0.0;
    for (const auto& e : v) {
      cum += e.w;
      if (cum >= k) {
        o.smallest[k - 1] = e.x;
        break;
      }
    }
    cum = 0.0;
    for (auto it = v.rbegin(); it != v.rend(); ++it) {
      cum += it->w;
      if (cum >= k) {
        o.largest[k - 1] = it->x;
        break;
      }
    }
  }
  return o;
}

}  // namespace

// Reads the by() option's variables (unabbreviated) into *out.
std::optional<ojson> gtByVars(SessionState& session, const eval::ParsedCommand& parsed,
                              std::vector<std::string>* out) {
  out->clear();
  for (const auto& kv : parsed.opts) {
    if (kv.first != "by") continue;
    if (kv.second.isBool) return rcErr("option by() incorrectly specified", 198);
    if (auto e = resolveVars(session, splitWs(kv.second.strValue), out)) return e;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// gstats summarize and gstats tabstat: gtools' statistics and gtools' tables.
// ---------------------------------------------------------------------------
//
// What gtools prints, carried in the block's `gtools` object (the frontend lays it out,
// table-format.js formatGtoolsSummarize):
//   detail  one 61-column panel per variable: percentiles, the four smallest and largest, Obs,
//           Sum of Wgt., Mean, Std. Dev., Variance, Skewness, Kurtosis; "(weighted)" over the
//           order statistics under weights (vs-stata bank 7f3c1b6a6a0bb9b4, 26c680b8d972df2e);
//   normal  (nodetail) Variable | Obs Mean Std. Dev. Min Max, a rule every separator() rows;
//   table   by() with more than one group, the tabstat option, and gstats tabstat: a column per
//           by() variable, the variable (or statistic) column, then the statistics (or the
//           variables), a rule after the header and after each group (928d089a9811ed74,
//           1b66187bb94bf186, ed43ff575dac3b9a).
// meanonly prints nothing. A cell is the text gtools' sprintf makes: a statistic in the display
// format (default %9.0g, padded to its width; a text longer than 11 falls back to the default),
// a whole count (n, nmissing, sum_w) trimmed with thousands commas; a group's label is its value
// label (longer than labelwidth(), default 16: its first labelwidth - 3 characters and "..."),
// its string, or its value in the by() variable's display format.

namespace {

void sourceMeta(SessionState& session, const std::string& name, std::string* format,
                std::string* label);

// sprintf(fmt, x) for a numeric format, padded to the format's width as Mata's sprintf pads it.
std::string gtSprintf(const std::string& fmtText, double x) {
  static const std::regex re(R"(^%(-)?0?([0-9]+)\.([0-9]+)([fgeFGE])(c)?$)");
  std::smatch m;
  if (!std::regex_match(fmtText, m, re)) return gtSprintf("%9.0g", x);
  fmt::StataFmtSpec sp;
  sp.leftJustify = m[1].matched;
  sp.hasWidth = true;
  sp.width = std::stoi(m.str(2));
  sp.prec = std::stoi(m.str(3));
  sp.conv = static_cast<char>(std::tolower(static_cast<unsigned char>(m.str(4)[0])));
  sp.groupThousands = m[5].matched;
  if (std::isnan(x)) return fmt::padToField(".", sp);
  return fmt::padToField(fmt::renderValue(x, sp).value_or("."), sp);
}

std::string gtTrim(const std::string& s) { return strutil::trim(s); }

// A statistic as gtools prints it in a table: the display format, the default when longer than 11.
std::string gtStatCell(const std::string& vfmt, const std::string& dfmt, double x) {
  std::string s = gtSprintf(vfmt, x);
  if (s.size() > 11) s = gtSprintf(dfmt, x);
  return s;
}

// The counts (n, nmissing, sum_w): a whole number trimmed with thousands commas.
std::string gtCountCell(const std::string& vfmt, const std::string& dfmt, double x) {
  if (!std::isnan(x) && x == std::round(x)) return gtTrim(gtSprintf("%25.0gc", x));
  (void)vfmt;
  return gtSprintf(dfmt, x);
}

struct GtStat {
  std::string key;   // gtStatistic's name
  double code = 0;   // gtools' statistic code
  std::string name;  // its table header
  std::string pretty;
};

std::string gtPth(double s) {
  const long long n = static_cast<long long>(s);
  const long long e2 = n % 100;
  if (e2 == 11 || e2 == 12 || e2 == 13) return "th";
  return n % 10 == 1 ? "st" : n % 10 == 2 ? "nd" : n % 10 == 3 ? "rd" : "th";
}

std::string gtNumG(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%g", v);
  return buf;
}

// One statistic by gtools' code: its key, plain and pretty names.
GtStat gtStatOfCode(double code) {
  static const std::map<double, std::array<const char*, 3>> kNamed = {
      {-1, {"sum", "sum", "Sum"}},            {-101, {"nansum", "nansum", "Sum"}},
      {-2, {"mean", "mean", "Mean"}},         {-26, {"geomean", "geomean", "Geometric mean"}},
      {-3, {"sd", "sd", "St Dev."}},          {-23, {"variance", "variance", "Variance"}},
      {-203, {"variance", "variance", "Variance"}},
      {-24, {"cv", "cv", "Coef. of variation"}},
      {-4, {"max", "max", "Max"}},            {-5, {"min", "min", "Min"}},
      {-25, {"range", "range", "Range"}},     {-6, {"count", "n", "Count"}},
      {50, {"median", "median", "Median"}},   {-9, {"iqr", "iqr", "IQR"}},
      {-10, {"first", "first", "First"}},     {-11, {"firstnm", "firstnm", "First Non-Miss."}},
      {-12, {"last", "last", "Last"}},        {-13, {"lastnm", "lastnm", "Last Non-Miss."}},
      {-15, {"semean", "semean", "SE Mean"}}, {-16, {"sebinomial", "sebinomial", "SE Mean (Binom)"}},
      {-17, {"sepoisson", "sepoisson", "SE Mean (Pois)"}},
      {-19, {"skewness", "skewness", "Skewness"}}, {-20, {"kurtosis", "kurtosis", "Kurtosis"}},
      {-21, {"rawsum", "rawsum", "Unweighted sum"}}, {-121, {"rawnansum", "rawnansum", "Unweighted sum"}},
      {-22, {"nmissing", "nmissing", "N Missing"}}, {-206, {"sum_w", "sum_w", "Sum Wgt."}},
      {-27, {"gini", "gini", "Gini Coefficient"}},
      {-27.1, {"gini|dropneg", "gini|dropneg", "Gini Coefficient (drop neg)"}},
      {-27.2, {"gini|keepneg", "gini|keepneg", "Gini Coefficient (keep neg)"}}};
  GtStat s;
  s.code = code;
  auto it = kNamed.find(code);
  if (it != kNamed.end()) {
    s.key = it->second[0];
    s.name = it->second[1];
    s.pretty = it->second[2];
    return s;
  }
  if (code > 1000 || code < -1000) {
    const bool top = code < 0;
    const double a = std::fabs(code) - 1000;
    const bool raw = std::floor(a) != a;
    const double k = std::floor(a);
    s.key = std::string(raw ? "rawselect" : "select") + (top ? "-" : "") + gtNumG(k);
    s.name = s.key;
    s.pretty = gtNumG(k) + gtPth(k) + (top ? " Largest" : " Smallest") + (raw ? " (Unw)" : "");
    return s;
  }
  s.key = "p" + gtNumG(code);
  s.name = s.key;
  s.pretty = gtNumG(code) + gtPth(code) + " Pctile";
  return s;
}

// A statistic as typed in gstats tabstat's statistics(): its aliases, p#, select#, rawselect#,
// n and q (p25 median p75). Statistics gtools has that this build does not compute are refused
// by name.
std::optional<ojson> gtParseStatList(const std::string& text, std::vector<GtStat>* out) {
  static const std::map<std::string, std::vector<const char*>> kAliases = {
      {"sum", {"su"}}, {"nansum", {"nansu"}}, {"mean", {"me", "mea"}},
      {"variance", {"var", "vari", "varia", "varian", "varianc"}}, {"max", {"ma"}},
      {"min", {"mi"}}, {"range", {"r", "ra", "ran", "rang"}}, {"count", {"co", "cou", "coun"}},
      {"median", {"med", "medi", "media"}}, {"percent", {"perc", "perce", "percen"}},
      {"semean", {"sem", "seme", "semea"}},
      {"sebinomial", {"seb", "sebi", "sebin", "sebino", "sebinom", "sebinomi", "sebinomia"}},
      {"sepoisson", {"sep", "sepo", "sepoi", "sepois", "sepoiss", "sepoisso"}},
      {"nunique", {"nuniq", "nuniqu"}}, {"nmissing", {"nmiss", "nmissi", "nmissin"}},
      {"skewness", {"sk", "ske", "skew", "skewn", "skewne", "skewnes"}},
      {"kurtosis", {"k", "ku", "kur", "kurt", "kurto", "kurtos", "kurtosi"}},
      {"rawsum", {"rawsu"}}, {"rawnansum", {"rawnansu"}}};
  static const std::map<std::string, double> kCode = {
      {"sum", -1},     {"nansum", -101},  {"mean", -2},      {"geomean", -26},   {"sd", -3},
      {"variance", -23}, {"cv", -24},     {"max", -4},       {"min", -5},        {"range", -25},
      {"count", -6},   {"median", 50},    {"iqr", -9},       {"first", -10},     {"firstnm", -11},
      {"last", -12},   {"lastnm", -13},   {"semean", -15},   {"sebinomial", -16},
      {"sepoisson", -17}, {"nmissing", -22}, {"skewness", -19}, {"kurtosis", -20},
      {"gini", -27},   {"gini|dropneg", -27.1}, {"gini|keepneg", -27.2}, {"rawsum", -21},
      {"rawnansum", -121}};
  static const std::regex rePct(R"(^p([0-9]+(\.[0-9]+)?)$)");
  static const std::regex reSel(R"(^(raw)?select(-?)([0-9]+)$)");
  for (std::string st : splitWs(text)) {
    st = lowerStr(st);
    if (st == "n") {
      out->push_back(gtStatOfCode(-6));
      continue;
    }
    if (st == "q") {
      for (double c : {25.0, 50.0, 75.0}) out->push_back(gtStatOfCode(c));
      continue;
    }
    for (const auto& kv : kAliases)
      for (const char* a : kv.second)
        if (st == a) st = kv.first;
    if (st == "percent" || st == "nunique" || st == "freq")
      return ojson(eval::unsupportedCommand("gstats tabstat, statistics(" + st + ")",
                                            std::nullopt, std::nullopt,
                                            "refused:gstats_tabstat_" + st,
                                            eval::UnsupportedCommandKind::kNotImplemented));
    auto c = kCode.find(st);
    if (c != kCode.end()) {
      out->push_back(gtStatOfCode(c->second));
      continue;
    }
    std::smatch m;
    if (std::regex_match(st, m, rePct)) {
      const double p = std::stod(m.str(1));
      if (p <= 0 || p >= 100) return rcErr("Invalid stat: (" + st + ")", 110);
      out->push_back(gtStatOfCode(p));
      continue;
    }
    if (std::regex_match(st, m, reSel)) {
      const double k = std::stod(m.str(3));
      if (k == 0)
        return rcErr("Invalid stat: (" + st + " not allowed; selection must be 1 or larger)", 110);
      const double code = (m.str(1).empty() ? 1000.0 : 1000.5) + k;
      out->push_back(gtStatOfCode(m.str(2) == "-" ? -code : code));
      continue;
    }
    return rcErr("Invalid stat: (" + st + ")", 110);
  }
  return std::nullopt;
}

// gtools' label of a group for one by() variable (see the section header).
std::string gtGroupLabel(SessionState& session, const std::string& var, const KeyCol& k,
                         size_t row, int maxlbl) {
  auto cut = [&](const std::string& s) {
    return static_cast<int>(s.size()) > maxlbl
               ? s.substr(0, static_cast<size_t>(std::max(0, maxlbl - 3))) + "..."
               : s;
  };
  if (k.isString) return cut(k.str[row]);
  const double x = k.num[row];
  auto vl = session.valueLabels.find(var);
  if (vl != session.valueLabels.end()) {
    std::string s;
    if (!std::isnan(x) && std::trunc(x) == x) {
      auto it = vl->second.find(static_cast<int>(x));
      if (it != vl->second.end()) s = it->second;
    }
    return cut(s);
  }
  std::string format, label;
  sourceMeta(session, var, &format, &label);
  return gtSprintf(format.empty() ? "%9.0g" : format, x);
}

struct GtTableOpts {
  bool colvar = false;
  bool pretty = false;
  bool nosep = false;
  int maxlbl = 16;
  std::string dfmt = "%9.0g";
  bool usevfmt = false;
};

// gtools' table (its printOutput) as cells: the header row, then one row per variable (or
// statistic) of each group, a group's labels on its first row only. val[g][v][k] is group g's
// statistic k of variable v.
ojson gtTableBlock(SessionState& session, const GtSample& s, const std::vector<std::string>& byVars,
                   const std::vector<std::string>& vars, const std::vector<GtStat>& stats,
                   const std::vector<std::vector<std::vector<double>>>& val, const GtTableOpts& o) {
  Datastore* ds = session.datastore();
  std::vector<KeyCol> keys;
  for (const auto& b : byVars) keys.push_back(readKeyCol(*ds, b));
  const size_t J = s.groups.size(), kv = vars.size(), ks = stats.size(), kby = byVars.size();
  const size_t per = o.colvar ? ks : kv;
  auto statName = [&](size_t k) { return o.pretty ? stats[k].pretty : stats[k].name; };
  auto cell = [&](size_t g, size_t v, size_t k) {
    std::string vfmt = o.dfmt;
    if (o.usevfmt) {
      std::string f, l;
      sourceMeta(session, vars[v], &f, &l);
      if (!f.empty()) vfmt = f;
    }
    const double c = stats[k].code;
    if (c == -6 || c == -22 || c == -206) return gtCountCell(vfmt, o.dfmt, val[g][v][k]);
    return gtStatCell(vfmt, o.dfmt, val[g][v][k]);
  };
  ojson head = ojson::array();
  for (const auto& b : byVars) head.push_back(b);
  head.push_back(o.colvar ? "statistic" : "variable");
  if (o.colvar)
    for (const auto& v : vars) head.push_back(v);
  else
    for (size_t k = 0; k < ks; ++k) head.push_back(statName(k));
  ojson rows = ojson::array();
  for (size_t g = 0; g < J; ++g) {
    for (size_t i = 0; i < per; ++i) {
      ojson row = ojson::array();
      for (size_t l = 0; l < kby; ++l)
        row.push_back(i == 0 ? gtGroupLabel(session, byVars[l], keys[l], s.groups[g].front(),
                                            o.maxlbl)
                             : std::string(" "));
      if (o.colvar) {
        row.push_back(statName(i));
        for (size_t v = 0; v < kv; ++v) row.push_back(cell(g, v, i));
      } else {
        row.push_back(vars[i]);
        for (size_t k = 0; k < ks; ++k) row.push_back(cell(g, i, k));
      }
      rows.push_back(row);
    }
  }
  // gtools blanks a by() label repeated from the row above (several by() variables, one row a
  // group) and draws a short rule where the first one changes.
  ojson extrasep = ojson::array();
  for (size_t r = 0; r <= rows.size(); ++r) extrasep.push_back(false);
  if (kby > 1 && per == 1 && !o.nosep && !rows.empty()) {
    std::vector<std::string> cmp(kby);
    for (size_t l = 0; l < kby; ++l) cmp[l] = rows[0][l].get<std::string>();
    for (size_t r = 1; r < rows.size(); ++r) {
      bool all = false;
      if (rows[r][0].get<std::string>() == cmp[0]) {
        rows[r][0] = "";
        all = true;
      } else {
        cmp[0] = rows[r][0].get<std::string>();
        extrasep[r + 1] = true;
      }
      for (size_t l = 1; l < kby; ++l) {
        if (rows[r][l].get<std::string>() == cmp[l] && all) {
          rows[r][l] = "";
        } else {
          cmp[l] = rows[r][l].get<std::string>();
          all = false;
        }
      }
    }
  }
  const bool showStub = per > 1 || J == 1;
  return ojson{{"layout", "table"}, {"kby", kby}, {"show_stub", showStub}, {"per", per},
               {"nosep", o.nosep}, {"head", head}, {"rows", rows}, {"extrasep", extrasep}};
}

// The 25 statistics of gstats summarize, detail in gtools' table order.
const std::vector<double>& gtSumCodes() {
  static const std::vector<double> k = {-6,  -206, -1,  -2,  -5,  -4,  -3,    -203,  1,
                                        5,   10,   25,  50,  75,  90,  95,    99,    -19,
                                        -20, 1002, 1003, 1004, -1004, -1003, -1002};
  return k;
}

std::vector<double> gtSumValues(const SumOut& o) {
  const auto& st = o.stats;
  auto g = [&](const char* k) { return st.at(k); };
  return {g("N"),   g("sum_w"), g("sum"), g("mean"), g("min"), g("max"), g("sd"),
          g("Var"), g("p1"),    g("p5"),  g("p10"),  g("p25"), g("p50"), g("p75"),
          g("p90"), g("p95"),   g("p99"), g("skewness"), g("kurtosis"), o.smallest[1],
          o.smallest[2], o.smallest[3], o.largest[3], o.largest[2], o.largest[1]};
}

// Options gstats summarize and tabstat share.
struct GtSumOpts {
  bool nodetail = false, meanonly = false, tabstat = false, noprint = false, pooled = false;
  bool matasave = false, save = false, nosep = false, pretty = false, formatFlag = false;
  int separator = 5, labelwidth = 16;
  std::string columns, format, statistics;
  bool haveStats = false, bothStats = false;
  bool formatArg = false;  // format(...) typed with an argument
};

std::optional<ojson> gtReadSumOpts(const eval::ParsedCommand& parsed, GtSumOpts* o) {
  for (const auto& kv : parsed.opts) {
    const std::string& k = kv.first;
    const std::string v = kv.second.isBool ? std::string() : strutil::trim(kv.second.strValue);
    if (k == "nodetail") o->nodetail = true;
    else if (k == "detail") {
    } else if (k == "meanonly") o->meanonly = true;
    else if (k == "tabstat") o->tabstat = true;
    else if (k == "noprint") o->noprint = true;
    else if (k == "pooled") o->pooled = true;
    else if (k == "matasave" || k == "matasavename") o->matasave = true;
    else if (k == "save") o->save = true;
    else if (k == "noseparator") o->nosep = true;
    else if (k == "prettystats") o->pretty = true;
    else if (k == "formatvar") o->formatFlag = true;
    else if (k == "format") {
      if (kv.second.isBool) o->formatFlag = true;
      else o->format = v;
      o->formatArg = !kv.second.isBool;
    } else if (k == "columns") o->columns = v;
    else if (k == "separator" || k == "labelwidth") {
      double d = 0;
      if (!parseDoubleStrict(v, &d) || std::trunc(d) != d)
        return rcErr("option " + k + "() incorrectly specified", 198);
      (k == "separator" ? o->separator : o->labelwidth) = static_cast<int>(d);
    } else if (k == "statistics" || k == "stats") {
      o->bothStats = o->bothStats || o->haveStats;
      o->haveStats = true;
      o->statistics = v;
    }
  }
  return std::nullopt;
}

std::optional<ojson> gtColumns(const std::string& in, const std::string& dflt, bool* colvar) {
  std::string c = in.empty() ? dflt : lowerStr(in);
  if (c == "var") c = "variables";
  if (c == "stat") c = "statistics";
  if (c != "variables" && c != "statistics")
    return rcErr("columns(" + in + ") not allowed. Available: variables, statistics", 198);
  *colvar = c == "variables";
  return std::nullopt;
}

ojson gtNotImplemented(const std::string& what, const std::string& tag) {
  return ojson(eval::unsupportedCommand(what, std::nullopt, std::nullopt, "refused:" + tag,
                                        eval::UnsupportedCommandKind::kNotImplemented));
}

}  // namespace

// gstats summarize, every form. r(): N, sum_w, sum, mean, min and max of the last variable of
// the last group; Var and sd unless meanonly; the percentiles, skewness, kurtosis and the four
// smallest and largest under detail (the default); all of them missing under tabstat (gtools
// fills them before its table only); and J, minJ, maxJ.
ojson gtSummarizeRun(const eval::ParsedCommand& parsed, SessionState& session,
                     const std::vector<std::string>& varsIn) {
  GtSumOpts o;
  if (auto e = gtReadSumOpts(parsed, &o)) return *e;
  // gtools' order: options its summarize syntax does not have (format is a flag there: each
  // variable's own display format; format(...) is one of them), then pooled with weights, then
  // what this build does not compute.
  if (o.haveStats || o.formatArg) {
    std::string listed;
    for (const auto& kv : parsed.opts)
      if (kv.first == "statistics" || kv.first == "stats" ||
          (kv.first == "format" && !kv.second.isBool))
        listed += (listed.empty() ? "" : " ") + kv.first + "(" + kv.second.strValue + ")";
    return rcErr("Unknown options (note not all display options are not allowed):\n    " + listed,
                 198);
  }
  if (o.pooled && !wkindOf(parsed).empty())
    return rcErr("Option -pooled- not allowed with weights", 198);
  if (o.pooled) return gtNotImplemented("gstats summarize, pooled", "gstats_summarize_pooled");
  if (o.matasave) return gtNotImplemented("gstats summarize, matasave", "gstats_summarize_matasave");
  ojson blocks = ojson::array();
  Datastore* ds = session.datastore();
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  // The variables: numeric ones; strings are listed and skipped.
  std::vector<std::string> all, vars, skipped;
  if (varsIn.empty()) {
    all = ds->names();
  } else if (auto e = resolveVars(session, varsIn, &all)) {
    return *e;
  }
  for (const auto& v : all) (ds->dtype(v) == "f64" ? vars : skipped).push_back(v);
  if (o.save) blocks.push_back(displayBlock("Warning: Option save not implemented; try -matasave-"));
  if (vars.empty()) {
    blocks.push_back(displayBlock("No numeric variables; nothing to do."));
    eval::replaceRClass(session.eval);
    for (const char* k : {"N", "sum_w", "sum"}) session.eval.rValues.set(k, 0.0);
    eval::declareRPosted(session.eval, "gstats", {"N", "sum_w", "sum"});
    return blocks;
  }
  if (!skipped.empty()) {
    std::string t = "Ignoring non-numeric variables:";
    for (const auto& v : skipped) t += "\n    " + v;
    blocks.push_back(displayBlock(t));
  }
  const int kstats = o.meanonly ? 6 : o.nodetail ? 8 : 25;
  bool colvar = false;
  if (o.tabstat && kstats > 8)
    blocks.push_back(displayBlock("(note: making table with 25 statistics from summarize, detail)"));
  if (auto e = gtColumns(o.columns, o.tabstat && kstats > 8 ? "variables" : "statistics", &colvar))
    return *e;
  std::vector<std::string> byVars;
  if (auto e = gtByVars(session, parsed, &byVars)) return *e;
  GtSample s;
  if (auto e = gtBuildSample(session, parsed, byVars, &s)) return *e;
  ds = session.datastore();
  if (s.groups.empty()) {
    blocks.push_back(displayBlock("(no observations)"));
    eval::replaceRClass(session.eval);
    for (const char* k : {"N", "sum_w", "sum"}) session.eval.rValues.set(k, 0.0);
    eval::declareRPosted(session.eval, "gstats", {"N", "sum_w", "sum"});
    return blocks;
  }
  // The statistics of every group and variable.
  std::vector<std::vector<SumOut>> outs(s.groups.size());
  for (size_t g = 0; g < s.groups.size(); ++g) {
    for (const auto& var : vars) {
      const double* col = ds->col(var).f64();
      std::vector<double> x, w;
      for (size_t r : s.groups[g]) {
        x.push_back(col[r]);
        w.push_back(s.w[r]);
      }
      outs[g].push_back(summarizeGroup(x, w, s.wkind));
    }
  }
  const SumOut& last = outs.back().back();
  // r().
  eval::replaceRClass(session.eval);
  std::vector<std::string> names;
  auto put = [&](const std::string& k, double v) {
    session.eval.rValues.set(k, o.tabstat ? kMiss : v);
    names.push_back(k);
  };
  for (const char* k : {"N", "sum_w", "sum", "mean", "min", "max"}) put(k, last.stats.at(k));
  if (!o.meanonly) {
    put("Var", last.stats.at("Var"));
    put("sd", last.stats.at("sd"));
  }
  if (!o.meanonly && !o.nodetail) {
    for (const char* k : {"p1", "p5", "p10", "p25", "p50", "p75", "p90", "p95", "p99", "skewness",
                          "kurtosis"})
      put(k, last.stats.at(k));
    for (int k = 1; k <= 4; ++k) put("smallest" + std::to_string(k), last.smallest[k - 1]);
    for (int k = 4; k >= 1; --k) put("largest" + std::to_string(k), last.largest[k - 1]);
  }
  gtPublishGroupSizes(session, s);
  for (const char* k : {"J", "minJ", "maxJ"}) names.push_back(k);
  eval::declareRPosted(session.eval, "gstats", names);
  if (o.noprint) return blocks;
  GtTableOpts to;
  to.colvar = colvar;
  to.pretty = o.pretty;
  to.maxlbl = 16;
  to.dfmt = "%9.0g";
  to.usevfmt = o.formatFlag;
  auto vfmtOf = [&](const std::string& var) {
    if (!o.formatFlag) return to.dfmt;
    std::string f, l;
    sourceMeta(session, var, &f, &l);
    return f.empty() ? to.dfmt : f;
  };
  ojson layout;
  if (s.groups.size() > 1 || o.tabstat) {
    std::vector<GtStat> stats;
    const auto& codes = gtSumCodes();
    for (int k = 0; k < kstats; ++k) stats.push_back(gtStatOfCode(codes[static_cast<size_t>(k)]));
    std::vector<std::vector<std::vector<double>>> val(s.groups.size());
    for (size_t g = 0; g < s.groups.size(); ++g)
      for (const auto& so : outs[g]) {
        std::vector<double> v = gtSumValues(so);
        v.resize(static_cast<size_t>(kstats));
        val[g].push_back(v);
      }
    layout = gtTableBlock(session, s, byVars, vars, stats, val, to);
  } else if (!o.meanonly && !o.nodetail) {
    ojson panels = ojson::array();
    for (size_t v = 0; v < vars.size(); ++v) {
      const SumOut& so = outs[0][v];
      const std::string vf = vfmtOf(vars[v]);
      auto c = [&](double x) { return gtStatCell(vf, to.dfmt, x); };
      auto n = [&](double x) {
        return gtTrim(!std::isnan(x) && x == std::round(x) ? gtSprintf("%15.0gc", x)
                                                            : "      " + gtSprintf(to.dfmt, x));
      };
      std::string format, label;
      sourceMeta(session, vars[v], &format, &label);
      ojson pct = ojson::array();
      for (const char* k : {"p1", "p5", "p10", "p25", "p50", "p75", "p90", "p95", "p99"})
        pct.push_back(c(so.stats.at(k)));
      ojson sm = ojson::array(), lg = ojson::array();
      for (int k = 0; k < 4; ++k) {
        sm.push_back(c(so.smallest[k]));
        lg.push_back(c(so.largest[k]));
      }
      panels.push_back({{"title", label.empty() ? vars[v] : label}, {"pct", pct},
                        {"smallest", sm}, {"largest", lg}, {"obs", n(so.stats.at("N"))},
                        {"sum_w", n(so.stats.at("sum_w"))}, {"mean", c(so.stats.at("mean"))},
                        {"sd", c(so.stats.at("sd"))}, {"var", c(so.stats.at("Var"))},
                        {"skewness", c(so.stats.at("skewness"))},
                        {"kurtosis", c(so.stats.at("kurtosis"))}});
    }
    layout = {{"layout", "detail"}, {"weighted", !s.wkind.empty()}, {"panels", panels}};
  } else if (!o.meanonly) {
    ojson rows = ojson::array();
    for (size_t v = 0; v < vars.size(); ++v) {
      const SumOut& so = outs[0][v];
      const std::string vf = vfmtOf(vars[v]);
      const double N = so.stats.at("N");
      const std::string obs =
          !std::isnan(N) && N == std::round(N) ? gtSprintf("%12.0gc", N) : "   " + gtSprintf(to.dfmt, N);
      rows.push_back({{"name", vars[v]}, {"obs", obs},
                      {"mean", gtStatCell(vf, to.dfmt, so.stats.at("mean"))},
                      {"sd", gtStatCell(vf, to.dfmt, so.stats.at("sd"))},
                      {"min", gtStatCell(vf, to.dfmt, so.stats.at("min"))},
                      {"max", gtStatCell(vf, to.dfmt, so.stats.at("max"))}});
    }
    layout = {{"layout", "normal"}, {"separator", o.separator}, {"rows", rows}};
  } else {
    return blocks;  // meanonly with one group prints nothing
  }
  blocks.push_back(ojson{{"type", "summarize"}, {"stats", ojson::object()}, {"gtools", layout}});
  return blocks;
}

// gstats tabstat: the table above over the statistics asked for (default n sum mean min max sd),
// weighted with gtools' rules for every weight type; r() holds J, minJ and maxJ.
ojson gtTabstatRun(const eval::ParsedCommand& parsed, SessionState& session,
                   const std::vector<std::string>& varsIn) {
  GtSumOpts o;
  if (auto e = gtReadSumOpts(parsed, &o)) return *e;
  if (o.pooled && !wkindOf(parsed).empty())
    return rcErr("Option -pooled- not allowed with weights", 198);
  if (o.pooled) return gtNotImplemented("gstats tabstat, pooled", "gstats_tabstat_pooled");
  if (o.matasave) return gtNotImplemented("gstats tabstat, matasave", "gstats_tabstat_matasave");
  ojson blocks = ojson::array();
  if (o.save) blocks.push_back(displayBlock("Warning: Option save not implemented; try -matasave-"));
  Datastore* ds = session.datastore();
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  std::vector<std::string> vars;
  if (varsIn.empty()) {
    vars = ds->names();
  } else if (auto e = resolveVars(session, varsIn, &vars)) {
    return *e;
  }
  for (const auto& v : vars)
    if (ds->dtype(v) != "f64") return rcErr("variable " + v + " not numeric", 7);
  if (o.nodetail || o.meanonly)
    return rcErr("Options -nodetail- and -meanonly- only allowed with gstats_summarize", 198);
  std::vector<GtStat> stats;
  if (!o.haveStats) {
    for (double c : {-6.0, -1.0, -2.0, -5.0, -4.0, -3.0}) stats.push_back(gtStatOfCode(c));
  } else {
    if (o.bothStats) return rcErr("statistics() and stats() are aliases; use only one", 198);
    if (auto e = gtParseStatList(o.statistics, &stats)) return *e;
  }
  bool colvar = false;
  if (auto e = gtColumns(o.columns, "statistics", &colvar)) return *e;
  GtTableOpts to;
  to.colvar = colvar;
  to.pretty = o.pretty;
  to.nosep = o.nosep;
  to.maxlbl = o.labelwidth;
  to.usevfmt = o.formatFlag;
  if (!o.format.empty()) to.dfmt = o.format;
  std::vector<std::string> byVars;
  if (auto e = gtByVars(session, parsed, &byVars)) return *e;
  GtSample s;
  if (auto e = gtBuildSample(session, parsed, byVars, &s)) return *e;
  ds = session.datastore();
  if (s.groups.empty()) {
    blocks.push_back(displayBlock("(no observations)"));
    return blocks;
  }
  std::vector<std::vector<std::vector<double>>> val(s.groups.size());
  for (size_t g = 0; g < s.groups.size(); ++g) {
    for (const auto& var : vars) {
      const double* col = ds->col(var).f64();
      std::vector<double> x, w;
      for (size_t r : s.groups[g]) {
        x.push_back(col[r]);
        w.push_back(s.w[r]);
      }
      std::vector<double> row;
      for (const auto& st : stats) {
        bool known = false;
        const double v = gtStatistic(st.key, x, w, s.wkind, &known);
        if (!known) return rcErr("Invalid stat: (" + st.name + ")", 110);
        row.push_back(v);
      }
      val[g].push_back(row);
    }
  }
  eval::replaceRClass(session.eval);
  gtPublishGroupSizes(session, s);
  eval::declareRPosted(session.eval, "gstats", {"J", "minJ", "maxJ"});
  if (o.noprint) return blocks;
  blocks.push_back(ojson{{"type", "summarize"},
                         {"stats", ojson::object()},
                         {"gtools", gtTableBlock(session, s, byVars, vars, stats, val, to)}});
  return blocks;
}

// ---------------------------------------------------------------------------
// gstats winsor with weights or by().
// ---------------------------------------------------------------------------

namespace {

// The source's display format and variable label as every reader resolves them.
void sourceMeta(SessionState& session, const std::string& name, std::string* format,
                std::string* label) {
  Datastore* ds = session.datastore();
  format->clear();
  label->clear();
  if (ds == nullptr) return;
  for (const VarInfo& v : ds->varlist()) {
    if (v.name != name) continue;
    *format = session.displayFormat(v);
    *label = v.label;
  }
  auto it = session.varMeta.find(name);
  if (it != session.varMeta.end() && it->second.label.has_value()) *label = *it->second.label;
}

std::string quoteLabel(const std::string& s) { return "`\"" + s + "\"'"; }

// Writes `values` (one per row, NaN missing) into `target` stored as `type`, creating it after the
// last variable or replacing an existing one in place, then gives it `format` and `label`.
std::optional<ojson> writeTarget(SessionState& session, const std::string& target,
                                 const std::vector<double>& values, const std::string& type,
                                 const std::string& format, const std::string& label,
                                 bool setMeta = true) {
  const std::string tmp = "__piet_gs_out";
  dropColumns(session, {tmp});
  std::vector<std::string> cells;
  cells.reserve(values.size());
  for (double v : values) cells.push_back(numCell(v));
  if (auto e = setColumn(session, tmp, cells, false, true, "double")) return e;
  std::vector<std::string> lines;
  if (columnExists(session, target)) {
    const std::string cur = storage::resolveReplaceType(session, target);
    if (cur != type) lines.push_back("quietly recast " + type + " " + target + ", force");
    lines.push_back("quietly replace " + target + " = " + tmp);
  } else {
    lines.push_back("quietly generate " + type + " " + target + " = " + tmp);
  }
  lines.push_back("quietly drop " + tmp);
  if (setMeta) {
    if (!format.empty()) lines.push_back("quietly format " + target + " " + format);
    lines.push_back("quietly label variable " + target + " " + quoteLabel(label));
  }
  for (const auto& line : lines) {
    ojson r = dispatch(line, session);
    if (auto e = firstError(r)) {
      dropColumns(session, {tmp});
      return e;
    }
  }
  return std::nullopt;
}

// The type of a result that may hold fractions, from a source of type `src`: the source's own
// when it holds them already (float, double), double for a long, else c(type).
std::string fractionalType(SessionState& session, const std::string& src) {
  if (src == "double" || src == "long") return "double";
  if (src == "float") return "float";
  return storage::resolveCreateType(session, "");
}

}  // namespace

// gstats winsor, every form (weights, by(), if/in or none of them), with gtools' rules:
// cuts(# #) percentiles in [0, 100], lower first (default 1 99); targets from gen(), from
// prefix()/suffix() (default suffix _w, or _tr with trim), or the sources themselves under
// replace; a target has its source's format and the source's variable label (its name when it
// has none), followed by " - Winsor (p#, p#)" or " - Trimmed (p#, p#)" under `label`, the
// cut points written as typed. Rows outside the sample are missing in a new target; an existing
// one keeps its values there unless if/in was given (then gtools empties it first, which noinit
// skips). The cut points are the summarize-rule percentiles of each group's sample values. A new
// target has its source's storage type and an existing one keeps its own (gtools'
// st_addvar(:type source) and in-place store), except that an integer type which cannot hold
// the values is promoted the way `replace` promotes (see the store rule below).
ojson gtWinsorRun(const eval::ParsedCommand& parsed, SessionState& session,
                  const std::vector<std::string>& varsIn) {
  std::string cutLoText = "1", cutHiText = "99", suffix, prefix;
  bool trim = false, replace = false, label = false, noInit = false, haveCuts = false;
  std::vector<std::string> genNames;
  bool haveGen = false;
  for (const auto& kv : parsed.opts) {
    const std::string& k = kv.first;
    const std::string v = kv.second.isBool ? std::string() : strutil::trim(kv.second.strValue);
    if (k == "cuts") {
      const std::vector<std::string> parts = splitWs(v);
      haveCuts = true;
      cutLoText = parts.size() > 0 ? parts[0] : "";
      cutHiText = parts.size() > 1 ? parts[1] : "";
      for (size_t i = 2; i < parts.size(); ++i) cutHiText += " " + parts[i];
    } else if (k == "suffix") {
      suffix = v;
    } else if (k == "prefix") {
      prefix = v;
    } else if (k == "gen" || k == "generate") {
      genNames = splitWs(v);
      haveGen = !genNames.empty();
    } else if (k == "trim") {
      trim = true;
    } else if (k == "replace") {
      replace = true;
    } else if (k == "label") {
      label = true;
    } else if (k == "noinit") {
      noInit = true;
    }
  }
  std::vector<std::string> vars;
  if (auto e = resolveVars(session, varsIn, &vars)) return *e;
  if (vars.empty()) return rcErr("varlist required", 100);
  {
    Datastore* ds0 = session.datastore();
    for (const auto& v : vars)
      if (ds0->dtype(v) != "f64") return rcErr("type mismatch", 109);
  }
  double cutLo = 1.0, cutHi = 99.0;
  if (haveCuts) {
    for (const std::string* t : {&cutLoText, &cutHiText}) {
      double d = 0;
      if (!parseDoubleStrict(*t, &d))
        return rcErr("'" + *t + "' found where number expected\nyou must pass two percentiles to "
                     "option -cuts()-", 7);
      (t == &cutLoText ? cutLo : cutHi) = d;
    }
    if (cutLo < 0 || cutLo > 100 || cutHi < 0 || cutHi > 100)
      return rcErr("percentiles in -cuts()- must be between 0 and 100", 198);
    if (cutLo > cutHi) return rcErr("specify the lower cutpoint first in -cuts()-", 198);
  }
  const int ways = (prefix.empty() && suffix.empty() ? 0 : 1) + (haveGen ? 1 : 0);
  if (ways > 1) return rcErr("Specify only one of prefix()/suffix() or generate.", 198);
  if (ways == 0) suffix = trim ? "_tr" : "_w";
  std::vector<std::string> targets;
  if (replace && ways == 0) {
    targets = vars;
  } else if (haveGen) {
    if (genNames.size() != vars.size())
      return rcErr("Specify the same number of targets as sources with -generate()-", 198);
    targets = genNames;
  } else {
    for (const auto& v : vars) targets.push_back(prefix + v + suffix);
  }
  for (const auto& t : targets) {
    if (!strutil::isValidStataIdentifier(t)) return rcErr(t + " invalid name", 198);
    if (!replace && columnExists(session, t)) return rcErr("variable " + t + " already defined", 110);
  }
  const bool ifIn = (parsed.ifExpr.has_value() && !strutil::trim(*parsed.ifExpr).empty()) ||
                    (parsed.inRange.has_value() && !strutil::trim(*parsed.inRange).empty());
  const bool emptyFirst = ifIn && replace && !noInit;
  if (emptyFirst)
    for (size_t i = 0; i < vars.size(); ++i)
      if (std::find(targets.begin(), targets.end(), vars[i]) != targets.end())
        return rcErr("gstats winsor: -replace- with source as target not allowed with if/in", 198);
  // The label's cut points as typed, a leading "." written "0.".
  auto cutText = [](std::string t) { return !t.empty() && t[0] == '.' ? "0" + t : t; };
  const std::string labelTail =
      !label ? std::string()
             : std::string(trim ? " - Trimmed (p" : " - Winsor (p") + cutText(cutLoText) + ", p" +
                   cutText(cutHiText) + ")";
  std::vector<std::string> byVars;
  if (auto e = gtByVars(session, parsed, &byVars)) return *e;
  GtSample s;
  if (auto e = gtBuildSample(session, parsed, byVars, &s)) return *e;
  Datastore* ds = session.datastore();
  // Every target's values and type first, then the writes.
  std::vector<std::vector<double>> outs(vars.size());
  std::vector<std::string> types(vars.size());
  for (size_t i = 0; i < vars.size(); ++i) {
    const std::vector<double> x = columnDoubles(*ds, vars[i]);
    std::vector<double>& out = outs[i];
    out.assign(x.size(), kMiss);
    const bool exists = columnExists(session, targets[i]);
    if (exists && !emptyFirst) {
      const std::vector<double> old = columnDoubles(*ds, targets[i]);
      for (size_t r = 0; r < out.size(); ++r)
        if (!s.use[r]) out[r] = old[r];
    }
    for (const auto& g : s.groups) {
      std::vector<WObs> v;
      for (size_t r : g)
        if (!std::isnan(x[r])) v.push_back({x[r], s.w[r]});
      std::stable_sort(v.begin(), v.end(), [](const WObs& a, const WObs& b) { return a.x < b.x; });
      const double lo = quantileSorted(v, cutLo), hi = quantileSorted(v, cutHi);
      for (size_t r : g) {
        const double xv = x[r];
        if (std::isnan(xv)) continue;
        double y = xv;
        if (trim) y = (xv < lo || xv > hi) ? kMiss : xv;
        else y = xv < lo ? lo : (xv > hi ? hi : xv);
        out[r] = y;
      }
    }
    // gtools stores into the target as it is: a new one is made with the source's type, an
    // existing one (replace) keeps its own. Stata documents no rounding rule for a plugin's
    // store of a fraction into an integer variable, so an integer type that cannot hold every
    // value is promoted along `replace`'s lattice instead (byte/int -> float on a fraction,
    // long -> double; byte -> int -> long on overflow) -- user ruling 2026-11-26, m15 S12
    // follow-up. Whole values that fit keep gtools' type.
    types[i] = storage::resolveReplaceType(session, exists ? targets[i] : vars[i]);
    if (storage::isIntegerType(types[i])) {
      bool anyValue = false, anyFraction = false;
      double lo = 0, hi = 0;
      for (double v : out) {
        if (std::isnan(v)) continue;
        if (std::trunc(v) != v) anyFraction = true;
        lo = anyValue ? std::min(lo, v) : v;
        hi = anyValue ? std::max(hi, v) : v;
        anyValue = true;
      }
      if (anyValue) types[i] = storage::promotedType(types[i], anyFraction, lo, hi);
    }
  }
  for (size_t i = 0; i < vars.size(); ++i) {
    const std::vector<double>& out = outs[i];
    const std::string& type = types[i];
    std::string format, srcLabel;
    sourceMeta(session, vars[i], &format, &srcLabel);
    if (srcLabel.empty()) srcLabel = vars[i];
    if (auto e = writeTarget(session, targets[i], out, type, format, srcLabel + labelTail))
      return *e;
  }
  eval::replaceRClass(session.eval);
  gtPublishGroupSizes(session, s);
  session.eval.rValues.set("cutlow", cutLo);
  session.eval.rValues.set("cuthigh", cutHi);
  eval::declareRPosted(session.eval, "gstats", {"J", "minJ", "maxJ", "cutlow", "cuthigh"});
  return mutationResult(session, "gen", targets);
}

// ---------------------------------------------------------------------------
// gstats transform / moving / range.
// ---------------------------------------------------------------------------

namespace {

struct TItem {
  std::string target, source;
  std::vector<std::string> spec;  // the statistic and its arguments, e.g. moving mean -1 1
};

bool isNumberText(const std::string& t, double* v) {
  if (t == ".") {
    *v = kMiss;
    return true;
  }
  return parseDoubleStrict(t, v);
}

// `#[stat]` of a range bound: the number (1 when only a sign is written) and the statistic.
bool parseRangeBound(const std::string& t, double* num, std::string* stat) {
  stat->clear();
  if (t == ".") {
    *num = kMiss;
    return true;
  }
  size_t i = 0;
  while (i < t.size() && (std::isdigit(static_cast<unsigned char>(t[i])) || t[i] == '.' ||
                          ((t[i] == '-' || t[i] == '+') && i == 0)))
    ++i;
  const std::string head = t.substr(0, i);
  *stat = lowerStr(t.substr(i));
  if (head.empty() || head == "+") *num = 1.0;
  else if (head == "-") *num = -1.0;
  else if (!parseDoubleStrict(head, num)) return false;
  return true;
}

const std::unordered_set<std::string>& movingStats() {
  static const std::unordered_set<std::string> k = {
      "mean", "geomean", "count", "nmissing", "sum", "rawsum", "nansum", "rawnansum", "median",
      "iqr", "sd", "variance", "cv", "max", "min", "range", "first", "last", "firstnm",
      "lastnm", "semean", "sebinomial", "sepoisson", "skewness", "kurtosis", "gini",
      "gini|dropneg", "gini|keepneg"};
  return k;
}

// A sub-statistic's full name from gtools' abbreviations (me for mean, sk for skewness, ...).
std::string innerStatAlias(const std::string& s) {
  static const std::map<std::string, std::string> k = {
      {"su", "sum"},        {"nansu", "nansum"},    {"me", "mean"},       {"mea", "mean"},
      {"var", "variance"},  {"vari", "variance"},   {"varia", "variance"}, {"varian", "variance"},
      {"varianc", "variance"}, {"ma", "max"},       {"mi", "min"},        {"r", "range"},
      {"ra", "range"},      {"ran", "range"},       {"rang", "range"},    {"co", "count"},
      {"cou", "count"},     {"coun", "count"},      {"med", "median"},    {"medi", "median"},
      {"media", "median"},  {"perc", "percent"},    {"perce", "percent"}, {"percen", "percent"},
      {"sem", "semean"},    {"seme", "semean"},     {"semea", "semean"},  {"seb", "sebinomial"},
      {"sebi", "sebinomial"}, {"sebin", "sebinomial"}, {"sebino", "sebinomial"},
      {"sebinom", "sebinomial"}, {"sebinomi", "sebinomial"}, {"sebinomia", "sebinomial"},
      {"sep", "sepoisson"}, {"sepo", "sepoisson"},  {"sepoi", "sepoisson"}, {"sepois", "sepoisson"},
      {"sepoiss", "sepoisson"}, {"sepoisso", "sepoisson"}, {"nuniq", "nunique"},
      {"nuniqu", "nunique"}, {"nmiss", "nmissing"}, {"nmissi", "nmissing"},
      {"nmissin", "nmissing"}, {"sk", "skewness"},  {"ske", "skewness"},  {"skew", "skewness"},
      {"skewn", "skewness"}, {"skewne", "skewness"}, {"skewnes", "skewness"}, {"k", "kurtosis"},
      {"ku", "kurtosis"},   {"kur", "kurtosis"},    {"kurt", "kurtosis"}, {"kurto", "kurtosis"},
      {"kurtos", "kurtosis"}, {"kurtosi", "kurtosis"}, {"rawsu", "rawsum"},
      {"rawnansu", "rawnansum"}};
  auto it = k.find(s);
  return it == k.end() ? s : it->second;
}

bool knownInnerStat(const std::string& s) {
  static const std::regex re(R"(^(p[0-9]+(\.[0-9]+)?|(raw)?select-?[0-9]+)$)");
  return movingStats().count(s) != 0 || std::regex_match(s, re);
}

// The type of a transform's result (gtools types a target from its statistic).
std::string transformType(SessionState& session, const std::vector<std::string>& spec,
                          const std::string& srcType) {
  const std::string& head = spec[0];
  std::string inner = head;
  if ((head == "moving" || head == "range") && spec.size() > 1) inner = spec[1];
  if (head == "shift") return srcType;
  static const std::regex reSel(R"(^(raw)?select-?[0-9]+$)");
  if (inner == "max" || inner == "min" || inner == "first" || inner == "last" ||
      inner == "firstnm" || inner == "lastnm" || std::regex_match(inner, reSel))
    return srcType;
  if (head == "cumsum" || inner == "sum" || inner == "rawsum" || inner == "nansum" ||
      inner == "rawnansum")
    return "double";
  if (inner == "count" || inner == "nmissing") return "long";
  return fractionalType(session, srcType);
}

}  // namespace

ojson gtTransformRun(const eval::ParsedCommand& parsed, SessionState& session,
                     const std::string& sub, const std::string& clist, bool quietGegen) {
  // Options.
  bool replace = false, autorename = false, noInit = false;
  std::vector<std::string> window, interval, cumby, shiftby;
  std::string ties = "default", labelFormat = "(#stat#) #sourcelabel#", types;
  for (const auto& kv : parsed.opts) {
    const std::string k = kv.first;
    const std::string v = kv.second.isBool ? std::string() : kv.second.strValue;
    if (k == "replace") replace = true;
    else if (k == "noinit") noInit = true;
    else if (k == "autorename") autorename = true;
    else if (k == "window") window = splitWs(v);
    else if (k == "interval") interval = splitWs(v);
    else if (k == "cumby") cumby = splitWs(v);
    else if (k == "shiftby") shiftby = splitWs(v);
    else if (k == "ties") ties = lowerStr(strutil::trim(v));
    else if (k == "labelformat") labelFormat = v;
    else if (k == "types") types = v;
  }
  // gtools' window(): both bounds, each a whole number or "." (r(7) otherwise).
  auto wholeOrMissing = [](const std::string& t) {
    double v = 0;
    return t == "." || (parseDoubleStrict(t, &v) && std::trunc(v) == v);
  };
  if (!window.empty()) {
    if (window.size() != 2)
      return rcErr("moving: option window() requires a lower and upper bound", 198);
    for (const auto& w : window)
      if (!wholeOrMissing(w)) return rcErr("moving: option window() requires integer inputs", 7);
  }
  // The clist: `(stat args) [target=]source ...`.
  std::vector<TItem> items;
  std::vector<std::string> curSpec;
  {
    size_t pos = 0;
    std::string text = clist;
    while (pos < text.size()) {
      while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
      if (pos >= text.size()) break;
      if (text[pos] == '(') {
        const size_t close = text.find(')', pos);
        if (close == std::string::npos) return rcErr("unmatched parenthesis", 198);
        std::string inside = text.substr(pos + 1, close - pos - 1);
        for (char& c : inside)
          if (c == '|') c = ' ';
        curSpec = splitWs(inside);
        for (auto& w : curSpec) w = lowerStr(w);
        if (sub == "moving" || sub == "range") curSpec.insert(curSpec.begin(), sub);
        pos = close + 1;
        continue;
      }
      size_t end = pos;
      while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])) &&
             text[end] != '(')
        ++end;
      std::string tok = text.substr(pos, end - pos);
      pos = end;
      std::string target;
      const size_t eq = tok.find('=');
      if (eq != std::string::npos) {
        target = tok.substr(0, eq);
        tok = tok.substr(eq + 1);
        if (tok.empty()) {
          while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
          size_t e2 = pos;
          while (e2 < text.size() && !std::isspace(static_cast<unsigned char>(text[e2]))) ++e2;
          tok = text.substr(pos, e2 - pos);
          pos = e2;
        }
      } else {
        // `target = source` written with blanks.
        size_t p2 = pos;
        while (p2 < text.size() && std::isspace(static_cast<unsigned char>(text[p2]))) ++p2;
        if (p2 < text.size() && text[p2] == '=') {
          target = tok;
          ++p2;
          while (p2 < text.size() && std::isspace(static_cast<unsigned char>(text[p2]))) ++p2;
          size_t e2 = p2;
          while (e2 < text.size() && !std::isspace(static_cast<unsigned char>(text[e2]))) ++e2;
          tok = text.substr(p2, e2 - p2);
          pos = e2;
        }
      }
      std::vector<std::string> sources;
      if (auto e = resolveVars(session, {tok}, &sources)) return *e;
      if (!target.empty() && sources.size() != 1) return rcErr("invalid syntax", 198);
      std::vector<std::string> spec = curSpec;
      if (spec.empty()) {
        if (sub == "moving" || sub == "range") return rcErr("invalid syntax", 198);
        spec = {"demean"};
      }
      for (const auto& src : sources) items.push_back({target, src, spec});
    }
  }
  if (items.empty()) return rcErr("varlist required", 100);
  // Complete each statistic from the options, and check it.
  static const std::unordered_set<std::string> kTransforms = {
      "demean", "demedian", "normalize", "standardize", "cumsum", "moving", "range", "rank",
      "shift"};
  bool noteNoWindow = false, noteNoInterval = false;
  for (auto& it : items) {
    auto& sp = it.spec;
    if (kTransforms.count(sp[0]) == 0) {
      std::string listed;
      for (const auto& w : sp) listed += (listed.empty() ? "" : "|") + w;
      return rcErr("Unknown transformations: " + listed, 198);
    }
    if (sp[0] == "moving") {
      // gtools: a bound not written inline comes from window(); each is a whole number or "."
      // (r(7)); both missing prints the note. The sub-statistic takes its aliases.
      if (sp.size() < 2) return rcErr("Unknown transformations: moving", 198);
      if (sp.size() > 4) return rcErr("Unknown transformations: moving|" + sp[1], 198);
      sp[1] = innerStatAlias(sp[1]);
      while (sp.size() < 4) {
        const size_t at = sp.size() - 2;
        sp.push_back(window.size() == 2 ? window[at] : ".");
      }
      for (size_t b = 2; b < 4; ++b)
        if (!wholeOrMissing(sp[b])) return rcErr("moving: option window requires integer inputs", 7);
      if (sp[2] == "." && sp[3] == ".") noteNoWindow = true;
      if (sp[1] == "percent" || sp[1] == "nunique")
        return rcErr("moving: " + sp[1] + " not implemented", 198);
      if (!knownInnerStat(sp[1])) return rcErr("moving: unknown sub-statistic " + sp[1], 198);
    } else if (sp[0] == "range") {
      if (sp.size() < 2) return rcErr("Unknown transformations: range", 198);
      sp[1] = innerStatAlias(sp[1]);
      if (sp[1] == "percent" || sp[1] == "nunique")
        return rcErr("range: " + sp[1] + " not implemented", 198);
      if (!knownInnerStat(sp[1])) return rcErr("range: unknown sub-statistic " + sp[1], 198);
      if (sp.size() == 2) {
        // No interval: gtools reads both bounds as missing (the whole group) and notes it.
        if (interval.size() >= 2) {
          for (const auto& w : interval) sp.push_back(w);
        } else {
          sp.push_back(".");
          sp.push_back(".");
          noteNoInterval = true;
        }
      }
      if (sp.size() == 4) sp.push_back(it.source);
      if (sp.size() != 5) return rcErr("range: invalid interval", 198);
      if (sp[2] == "." && sp[3] == ".") noteNoInterval = true;
    } else if (sp[0] == "cumsum") {
      if (sp.size() == 1)
        for (const auto& w : cumby) sp.push_back(w);
      if (sp.size() > 3 || (sp.size() >= 2 && sp[1] != "+" && sp[1] != "-"))
        return rcErr("cumsum: invalid sort direction", 198);
    } else if (sp[0] == "shift") {
      if (sp.size() == 1)
        for (const auto& w : shiftby) sp.push_back(w);
      double k = 0;
      if (sp.size() != 2 || !parseDoubleStrict(sp[1], &k) || std::trunc(k) != k)
        return rcErr("shift requires an integer lag or lead", 198);
    } else if (sp.size() != 1) {
      return rcErr("Unknown transformations: " + sp[0], 198);
    }
    if (it.target.empty()) {
      if (autorename) {
        std::string st;
        for (const auto& w : sp) st += (st.empty() ? "" : "_") + w;
        it.target = it.source + "_" + st;
      } else {
        it.target = it.source;
      }
    }
    if (!strutil::isValidStataIdentifier(it.target)) return rcErr(it.target + " invalid name", 198);
    if (!replace && columnExists(session, it.target))
      return rcErr("gstats_transform: target " + it.target + " exists without replace", 198);
  }
  static const std::set<std::string> kTies = {"default", "unique", "stableunique", "field",
                                              "track"};
  if (kTies.count(ties) == 0) return rcErr("ties() must be one of default, unique, stableunique, field or track", 198);
  std::vector<std::string> byVars;
  if (auto e = gtByVars(session, parsed, &byVars)) return *e;
  GtSample s;
  if (auto e = gtBuildSample(session, parsed, byVars, &s)) return *e;
  if (!s.wkind.empty())
    return ojson(eval::unsupportedCommand("gstats " + sub + " with weights", std::nullopt,
                                          std::nullopt, "refused:gstats_transform_weights",
                                          eval::UnsupportedCommandKind::kNotImplemented));
  std::vector<std::string> typeList = splitWs(types);
  std::vector<std::string> written;
  const bool ifIn = (parsed.ifExpr.has_value() && !strutil::trim(*parsed.ifExpr).empty()) ||
                    (parsed.inRange.has_value() && !strutil::trim(*parsed.inRange).empty());
  for (size_t idx = 0; idx < items.size(); ++idx) {
    const TItem& it = items[idx];
    Datastore* ds = session.datastore();
    if (ds->dtype(it.source) != "f64")
      return rcErr("'" + it.source + "' found where numeric variable expected", 7);
    const std::vector<double> x = columnDoubles(*ds, it.source);
    std::vector<double> out(x.size(), kMiss);
    // Rows outside the sample: missing in a new target; an existing one keeps its values there
    // unless if/in was given (gtools empties the target first then, which noinit skips).
    if (columnExists(session, it.target) && !(ifIn && !noInit)) {
      const std::vector<double> old = columnDoubles(*ds, it.target);
      for (size_t r = 0; r < out.size(); ++r)
        if (!s.use[r]) out[r] = old[r];
    }
    const auto& sp = it.spec;
    const std::string& head = sp[0];
    // A range bound's statistic is computed over the whole sample of its variable.
    std::vector<double> rangeVar;
    double loNum = 0, hiNum = 0, loScale = 1, hiScale = 1;
    if (head == "range") {
      std::vector<std::string> rv;
      if (auto e = resolveVars(session, {sp[4]}, &rv)) return *e;
      if (rv.size() != 1) return rcErr("range: one interval variable expected", 198);
      ds = session.datastore();
      rangeVar = columnDoubles(*ds, rv[0]);
      std::string loStat, hiStat;
      if (!parseRangeBound(sp[2], &loNum, &loStat) || !parseRangeBound(sp[3], &hiNum, &hiStat))
        return rcErr("range: invalid interval " + sp[2] + " " + sp[3], 198);
      std::vector<double> all;
      for (size_t r = 0; r < rangeVar.size(); ++r)
        if (s.use[r]) all.push_back(rangeVar[r]);
      for (auto [statName, scale] : {std::pair<std::string, double*>{loStat, &loScale},
                                     std::pair<std::string, double*>{hiStat, &hiScale}}) {
        if (statName.empty()) continue;
        bool known = false;
        *scale = gtStatistic(statName, all, {}, "", &known);
        if (!known) return rcErr("range: unknown statistic " + statName, 198);
      }
    }
    for (const auto& g : s.groups) {
      const size_t n = g.size();
      std::vector<double> gx(n);
      for (size_t i = 0; i < n; ++i) gx[i] = x[g[i]];
      if (head == "demean" || head == "demedian" || head == "normalize" || head == "standardize") {
        bool known = false;
        const double c = gtStatistic(head == "demedian" ? "median" : "mean", gx, {}, "", &known);
        const double sd =
            (head == "normalize" || head == "standardize") ? gtStatistic("sd", gx, {}, "", &known) : 1.0;
        for (size_t i = 0; i < n; ++i)
          if (!std::isnan(gx[i])) out[g[i]] = (gx[i] - c) / sd;
      } else if (head == "cumsum") {
        std::vector<size_t> order(n);
        for (size_t i = 0; i < n; ++i) order[i] = i;
        if (sp.size() >= 2) {
          std::vector<double> key = gx;
          if (sp.size() == 3) {
            std::vector<std::string> kv;
            if (auto e = resolveVars(session, {sp[2]}, &kv)) return *e;
            const std::vector<double> kcol = columnDoubles(*session.datastore(), kv[0]);
            for (size_t i = 0; i < n; ++i) key[i] = kcol[g[i]];
          }
          const bool desc = sp[1] == "-";
          std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            const double ka = key[a], kb = key[b];
            if (std::isnan(ka) || std::isnan(kb)) return !std::isnan(ka) && std::isnan(kb);
            return desc ? ka > kb : ka < kb;
          });
        }
        double run = 0.0;
        for (size_t i : order) {
          if (std::isnan(gx[i])) continue;
          run += gx[i];
          out[g[i]] = run;
        }
      } else if (head == "shift") {
        const long long k = static_cast<long long>(std::stod(sp[1]));
        for (size_t i = 0; i < n; ++i) {
          const long long j = static_cast<long long>(i) + k;
          if (j >= 0 && j < static_cast<long long>(n)) out[g[i]] = gx[static_cast<size_t>(j)];
        }
      } else if (head == "rank") {
        std::vector<size_t> idx;
        for (size_t i = 0; i < n; ++i)
          if (!std::isnan(gx[i])) idx.push_back(i);
        std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return gx[a] < gx[b]; });
        const size_t m = idx.size();
        size_t a = 0;
        while (a < m) {
          size_t b = a;
          while (b + 1 < m && gx[idx[b + 1]] == gx[idx[a]]) ++b;
          for (size_t q = a; q <= b; ++q) {
            double r;
            if (ties == "field") r = static_cast<double>(m - b);
            else if (ties == "track") r = static_cast<double>(a + 1);
            else if (ties == "unique" || ties == "stableunique") r = static_cast<double>(q + 1);
            else r = (static_cast<double>(a + 1) + static_cast<double>(b + 1)) / 2.0;
            out[g[idx[q]]] = r;
          }
          a = b + 1;
        }
      } else if (head == "moving") {
        double lo = 0, hi = 0;
        isNumberText(sp[2], &lo);
        isNumberText(sp[3], &hi);
        for (size_t i = 0; i < n; ++i) {
          const long long ii = static_cast<long long>(i);
          long long from = std::isnan(lo) ? 0 : ii + static_cast<long long>(lo);
          long long to = std::isnan(hi) ? static_cast<long long>(n) - 1 : ii + static_cast<long long>(hi);
          if (from < 0 || to > static_cast<long long>(n) - 1 || from > to) continue;
          std::vector<double> win(gx.begin() + from, gx.begin() + to + 1);
          bool known = false;
          out[g[i]] = gtStatistic(sp[1], win, {}, "", &known);
        }
      } else if (head == "range") {
        for (size_t i = 0; i < n; ++i) {
          const double c = rangeVar[g[i]];
          if (std::isnan(c)) continue;
          const double lob = std::isnan(loNum) ? -INFINITY : c + loNum * loScale;
          const double hib = std::isnan(hiNum) ? INFINITY : c + hiNum * hiScale;
          std::vector<double> win;
          for (size_t j = 0; j < n; ++j) {
            const double v = rangeVar[g[j]];
            if (!std::isnan(v) && v >= lob && v <= hib) win.push_back(gx[j]);
          }
          bool known = false;
          out[g[i]] = gtStatistic(sp[1], win, {}, "", &known);
        }
      }
    }
    for (double& v : out)
      if (!std::isfinite(v)) v = kMiss;
    const std::string srcType = storage::resolveReplaceType(session, it.source);
    std::string type = idx < typeList.size() && !typeList[idx].empty()
                           ? typeList[idx]
                           : transformType(session, sp, srcType);
    if (storage::isIntegerType(type))
      for (double v : out)
        if (!std::isnan(v) && std::trunc(v) != v) {
          type = fractionalType(session, type);
          break;
        }
    std::string format, srcLabel;
    sourceMeta(session, it.source, &format, &srcLabel);
    std::string statText;
    for (const auto& w : sp) statText += (statText.empty() ? "" : "|") + w;
    std::string label = labelFormat;
    auto replaceAll = [](std::string& t, const std::string& a, const std::string& b) {
      for (size_t p = t.find(a); p != std::string::npos; p = t.find(a, p + b.size()))
        t.replace(p, a.size(), b);
    };
    replaceAll(label, "#stat#", statText);
    replaceAll(label, "#sourcelabel#", srcLabel.empty() ? it.source : srcLabel);
    replaceAll(label, "#source#", it.source);
    if (auto e = writeTarget(session, it.target, out, type, format, label)) return *e;
    written.push_back(it.target);
  }
  eval::replaceRClass(session.eval);
  if (!quietGegen) {
    gtPublishGroupSizes(session, s);
    eval::declareRPosted(session.eval, "gstats", {"J", "minJ", "maxJ"});
  }
  // gtools' parsing notes, printed before the result.
  if (!noteNoWindow && !noteNoInterval) return mutationResult(session, "gen", written);
  ojson blocks = ojson::array();
  if (noteNoWindow) blocks.push_back(displayBlock("note: requested moving statistic without a window"));
  if (noteNoInterval)
    blocks.push_back(displayBlock("note: requested range statistic without an interval"));
  blocks.push_back(mutationResult(session, "gen", written));
  return blocks;
}

}  // namespace piet::handlers::gtools_detail

namespace piet::handlers {

using namespace gtools_detail;

// gegen's gtools functions where egen's path does not serve them: a string source of a
// numeric function is gtools' r(7) "<fcn>(varlist) must call a numeric variable list." (vs-stata
// bank 3e0be9249e145d58), and a weighted statistic (78caa262aec3d9e8 aweights, 00091eb14b81c214
// fweights, 551793d7ea886a60 iweights, 2eff9fc4a477e737 pweights) is computed per by() group with
// the weighted statistics above and written to every observation of the group in the sample.
bool runGegenGtools(const eval::ParsedCommand& parsed, SessionState& session,
                    const std::string& typeToken, const std::string& name,
                    const std::string& fcnIn, const std::string& args,
                    std::vector<ojson>* blocks) {
  const std::string typed = strutil::trim(fcnIn);
  std::string fcn = strutil::lower(typed);
  static const std::map<std::string, std::string> kAlias = {
      {"total", "sum"},         {"var", "variance"}, {"sem", "semean"}, {"seb", "sebinomial"},
      {"sep", "sepoisson"},     {"kurt", "kurtosis"}, {"skew", "skewness"}};
  if (auto it = kAlias.find(fcn); it != kAlias.end()) fcn = it->second;
  static const std::set<std::string> kNumeric = {
      "sum", "nansum", "mean", "geomean", "sd", "variance", "cv", "max", "min", "range",
      "median", "iqr", "semean", "sebinomial", "sepoisson", "skewness", "kurtosis", "pctile",
      "select", "gini", "gini|dropneg", "gini|keepneg"};
  const bool weighted = parsed.weightVar.has_value() && !strutil::trim(*parsed.weightVar).empty();
  // The Gini is gtools' alone (egen has none): computed here with or without weights.
  const bool gini = fcn.rfind("gini", 0) == 0;
  if (kNumeric.count(fcn) == 0 && !(weighted && fcn == "count")) {
    if (!weighted) return false;
    // egen's path reads no weight: a weighted function this file does not compute is refused.
    blocks->push_back(ojson(eval::unsupportedCommand(
        "gegen " + fcn + "() with weights", std::nullopt, std::nullopt,
        "refused:gegen_weighted_" + fcn, eval::UnsupportedCommandKind::kNotImplemented)));
    return true;
  }
  Datastore* ds = session.datastore();
  if (ds == nullptr) return false;
  const std::vector<std::string> argWords = splitWs(args);
  for (const auto& w : argWords) {
    if (!ds->has(w) || ds->dtype(w) == "f64") continue;
    blocks->push_back(rcErr(typed + "(varlist) must call a numeric variable list.", 7));
    return true;
  }
  if (!weighted && !gini) return false;
  if (fcn == "select" || fcn == "geomean" || fcn == "sebinomial" || fcn == "sepoisson") {
    blocks->push_back(ojson(eval::unsupportedCommand(
        "gegen " + fcn + "() with weights", std::nullopt, std::nullopt,
        "refused:gegen_weighted_" + fcn, eval::UnsupportedCommandKind::kNotImplemented)));
    return true;
  }
  std::string stat = fcn;
  if (fcn == "pctile") {
    std::string p = "50";
    for (const auto& kv : parsed.opts)
      if (kv.first == "p" && !kv.second.isBool) p = strutil::trim(kv.second.strValue);
    stat = "p" + p;
  }
  if (!strutil::isValidStataIdentifier(name)) {
    blocks->push_back(rcErr(name + " invalid name", 198));
    return true;
  }
  if (columnExists(session, name)) {
    bool replace = false;
    for (const auto& kv : parsed.opts) replace = replace || kv.first == "replace";
    if (!replace) {
      blocks->push_back(rcErr("variable " + name + " already defined", 110));
      return true;
    }
  }
  // The argument: a variable, or an expression evaluated into a scratch column.
  std::string source;
  std::vector<double> x;
  if (argWords.size() == 1 && ds->has(argWords[0])) {
    source = argWords[0];
    x = columnDoubles(*ds, source);
  } else {
    const std::string tmp = "__piet_gg_arg";
    dropColumns(session, {tmp});
    ojson made = dispatch("quietly generate double " + tmp + " = " + args, session);
    if (auto e = firstError(made)) {
      blocks->push_back(*e);
      return true;
    }
    x = columnDoubles(*session.datastore(), tmp);
    dropColumns(session, {tmp});
  }
  std::vector<std::string> byVars;
  if (auto e = gtByVars(session, parsed, &byVars)) {
    blocks->push_back(*e);
    return true;
  }
  GtSample s;
  if (auto e = gtBuildSample(session, parsed, byVars, &s)) {
    blocks->push_back(*e);
    return true;
  }
  std::vector<double> out(x.size(), kMiss);
  for (const auto& g : s.groups) {
    std::vector<double> gx, gw;
    for (size_t r : g) {
      gx.push_back(x[r]);
      gw.push_back(s.w[r]);
    }
    bool known = false;
    const double v = gtStatistic(stat, gx, gw, s.wkind, &known);
    if (!known) {
      blocks->push_back(rcErr(typed + "() is neither a gtools nor an egen function", 133));
      return true;
    }
    for (size_t r : g) out[r] = std::isfinite(v) ? v : kMiss;
  }
  const std::string srcType =
      source.empty() ? std::string("double") : storage::resolveReplaceType(session, source);
  std::string type = strutil::trim(typeToken);
  if (type.empty()) {
    if (stat == "max" || stat == "min") type = srcType;
    else if (stat == "sum" || stat == "nansum") type = "double";
    else if (gini) type = srcType == "double" ? "double" : storage::resolveCreateType(session, "");
    else type = fractionalType(session, srcType);
  }
  if (auto e = writeTarget(session, name, out, type, "", "")) {
    blocks->push_back(*e);
    return true;
  }
  eval::replaceRClass(session.eval);
  double used = 0;
  for (const auto& g : s.groups) used += static_cast<double>(g.size());
  session.eval.rValues.set("N", used);
  gtPublishGroupSizes(session, s);
  eval::declareRPosted(session.eval, "gegen", {"N", "J", "minJ", "maxJ"});
  blocks->push_back(mutationResult(session, "gen", {name}));
  return true;
}

}  // namespace piet::handlers

// ---------------------------------------------------------------------------
// gstats hdfe / residualize: the sources less their projection on the absorbed fixed effects.
// ---------------------------------------------------------------------------
//
// The sample: rows in if/in with a usable weight whose sources and absorb() variables are all
// nonmissing (missing absorb levels are a level of their own under absorbmissing); a row missing
// in any source leaves the sample of every source. r(nabsorb) is the 1 x k vector of the
// absorbed variables' level counts.
//
// THE PROJECTION. A "sweep" over one absorbed variable replaces each value by its deviation from
// the (weighted) mean of its level. With one absorbed variable one sweep is the answer:
// r(algorithm) "direct", r(iter) = r(feval) = 1. With several, gtools' default algorithm is a
// conjugate gradient, r(algorithm) "cg", on the operator I - T, where T is the symmetric sweep:
// the absorbed variables ordered by their number of levels (fewest first, ties in absorb()
// order) and swept forward and back again (1, ..., k, ..., 1: 2k - 1 sweeps). All sources are
// solved together, each with its own step sizes, and stop together:
//   x = the sources; xx = <x, x>; r = T x - x (one evaluation of T); rr = <r, r>; u = r
//   while fewer than maxiter() steps are taken and the improvement exceeds tolerance():
//     v = u - T u (one evaluation); a = rr / <u, v>; s = a rr; xx = xx - s;
//     improvement = sqrt(the largest s / xx over the sources);
//     x = x + a u; r = r - a v; b = <r, r> / rr; rr = <r, r>; u = r + b u;
//     when s is below the double epsilon 2.22e-16 the solve is taken as converged: one more
//     symmetric sweep is applied to x (one evaluation) and the loop ends.
// Inner products are weighted by the row weights; a denominator smaller in magnitude than
// 2.22e-16 is replaced by 2.22e-16 with its sign. r(iter) counts the steps and r(feval) the
// evaluations of T; using all maxiter() steps is gtools' r(430). tolerance() defaults to 1e-8 and
// maxiter() to 100,000 ("." for no limit).
// That solve is run as it is, on the sources as they are: its residuals, r(iter), r(feval),
// r(430) and the traceiter lines are gtools'. Two of its guards are absolute, not relative to
// the data: the 2.22e-16 test on s ends the solve, and a denominator below 2.22e-16 is replaced
// by it. On small data (a source divided by 2^12 and below) they act before the solve has met
// its own tolerance, and the residuals it returns are those of an unfinished solve (y / 2^20:
// 1.8e-7 relative error; y / 2^40: 1e-2, stopped after one step). So, per source, the solve
// notes whether a guard acted -- the 2.22e-16 end, or a replaced denominator <u, v>, xx or rr
// of that source -- at a step whose own improvement, sqrt(s / xx) computed with the true
// <u, v>, was still above tolerance(). Only such a source's residuals are computed again: the
// source alone, multiplied by the power of two that brings its sum of squares into
// [2^40, 2^42) (at that size the guards cannot act before a relative improvement of about 1e-14),
// solved the same way and divided by the power at the end (exact in binary; the residual is
// linear in the source). r(iter) and r(feval) stay the counts of gtools' own solve; using all
// maxiter() steps in the second solve is r(430) too. A source the guards did not stop early
// keeps gtools' residuals, step for step.
namespace piet::handlers::gtools_detail {

namespace {

constexpr double kGtEps = 2.22e-16;

struct FeIndex {
  std::vector<int> level;      // per sample row
  std::vector<double> wsum;    // per level
  int nLevels = 0;
};

using Columns = std::vector<std::vector<double>>;

// One sweep over f: y less the weighted mean of its level; returns the largest |mean| removed.
double sweepOnce(const FeIndex& f, const std::vector<double>& w, std::vector<double>* y) {
  std::vector<double> s(static_cast<size_t>(f.nLevels), 0.0);
  for (size_t i = 0; i < y->size(); ++i) s[static_cast<size_t>(f.level[i])] += w[i] * (*y)[i];
  double big = 0.0;
  for (size_t j = 0; j < s.size(); ++j) {
    s[j] /= f.wsum[j];
    big = std::max(big, std::fabs(s[j]));
  }
  for (size_t i = 0; i < y->size(); ++i) (*y)[i] -= s[static_cast<size_t>(f.level[i])];
  return big;
}

// T: the symmetric sweep of every column of `in` into `out`; returns the largest |mean| removed.
double symmetricSweep(const std::vector<FeIndex>& fes, const std::vector<size_t>& order,
                      const std::vector<double>& w, const Columns& in, Columns* out) {
  const size_t k = order.size();
  double big = 0.0;
  out->resize(in.size());
  for (size_t c = 0; c < in.size(); ++c) {
    (*out)[c] = in[c];
    for (size_t l = 0; l + 1 < 2 * k; ++l) {
      const size_t at = l < k ? l : 2 * k - 2 - l;
      big = std::max(big, sweepOnce(fes[order[at]], w, &(*out)[c]));
    }
  }
  return big;
}

double gtDivide(double a, double b) {
  return b > 0 ? a / std::max(b, kGtEps) : a / std::min(b, -kGtEps);
}

double wdot(const std::vector<double>& a, const std::vector<double>& b,
            const std::vector<double>& w) {
  double t = 0.0;
  for (size_t i = 0; i < a.size(); ++i) t += w[i] * a[i] * b[i];
  return t;
}

void appendf(std::string* out, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void appendf(std::string* out, const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  *out += buf;
}

struct SolveOutcome {
  long long iter = 0;
  long long feval = 0;
  bool exceeded = false;
  std::string trace;
  std::vector<bool> early;  // per source: a guard acted before its improvement met tolerance()
};

// True when gtDivide replaces the denominator b by the signed epsilon.
bool guardActs(double b) { return std::fabs(b) < kGtEps; }

// The conjugate gradient of the header, in place on x, on the sources as they are.
SolveOutcome conjugateGradient(const std::vector<FeIndex>& fes, const std::vector<size_t>& order,
                               const std::vector<double>& w, Columns* x, double tol,
                               long long maxiter) {
  SolveOutcome o;
  const size_t kt = x->size();
  std::vector<double> xx(kt), rr(kt), alpha(kt), step(kt), ownImprovement(kt);
  std::vector<bool> guarded(kt);
  o.early.assign(kt, false);
  for (size_t k = 0; k < kt; ++k) xx[k] = wdot((*x)[k], (*x)[k], w);
  Columns r, u, v;
  o.feval = 1;
  const double first = symmetricSweep(fes, order, w, *x, &r);
  for (size_t k = 0; k < kt; ++k) {
    for (size_t i = 0; i < r[k].size(); ++i) r[k][i] -= (*x)[k][i];
    rr[k] = wdot(r[k], r[k], w);
  }
  u = r;
  appendf(&o.trace, "\tCG: |x - Tx| = %.9g\n", first);
  long long iter = 0;
  double improvement = 1.0;
  while (((iter++ < maxiter) ? true : maxiter == 0) && improvement > tol) {
    ++o.feval;
    symmetricSweep(fes, order, w, u, &v);
    double worst = 0.0;
    for (size_t k = 0; k < kt; ++k) {
      for (size_t i = 0; i < v[k].size(); ++i) v[k][i] = u[k][i] - v[k][i];
      const double uv = wdot(u[k], v[k], w);
      // The step's own improvement, with the true <u, v> (infinite when it is not positive).
      const double trueStep = uv > 0.0 ? rr[k] * rr[k] / uv : kMiss;
      const double trueXx = xx[k] - trueStep;
      ownImprovement[k] = (!std::isnan(trueStep) && trueXx > 0.0)
                              ? std::sqrt(trueStep / trueXx)
                              : std::numeric_limits<double>::infinity();
      guarded[k] = guardActs(uv);
      alpha[k] = gtDivide(rr[k], uv);
      step[k] = alpha[k] * rr[k];
      xx[k] -= step[k];
      guarded[k] = guarded[k] || guardActs(xx[k]);
      worst = std::max(worst, gtDivide(step[k], xx[k]));
    }
    for (size_t k = 0; k < kt; ++k) {
      for (size_t i = 0; i < u[k].size(); ++i) {
        (*x)[k][i] += alpha[k] * u[k][i];
        r[k][i] -= alpha[k] * v[k][i];
      }
      const double before = rr[k];
      guarded[k] = guarded[k] || guardActs(before);
      rr[k] = wdot(r[k], r[k], w);
      const double beta = gtDivide(rr[k], before);
      for (size_t i = 0; i < u[k].size(); ++i) u[k][i] = r[k][i] + beta * u[k][i];
    }
    improvement = std::sqrt(worst);
    double stepNorm = 0.0;
    for (double s : step) stepNorm += s * s;
    appendf(&o.trace, "\tCG (%lld): |improvement| = %12.9g, ||a r|| = %12.9g\n", iter,
            improvement, std::sqrt(stepNorm));
    // gtools' "largest |s|": the first source's s as it is, then any later |s| above it.
    double largest = step[0];
    for (size_t k = 1; k < kt; ++k) largest = std::max(largest, std::fabs(step[k]));
    const bool epsilonEnd = largest < kGtEps;
    for (size_t k = 0; k < kt; ++k)
      if ((guarded[k] || epsilonEnd) && ownImprovement[k] > tol) o.early[k] = true;
    if (epsilonEnd) {
      appendf(&o.trace,
              "(note: CG algorithm eps. close to 0 (%.9f); assuming convergence to avoid "
              "numerical precision errors)\n",
              largest);
      ++o.feval;
      Columns swept;
      symmetricSweep(fes, order, w, *x, &swept);
      *x = std::move(swept);
      improvement = 0.0;
    }
  }
  --iter;
  appendf(&o.trace, "CG: %lld iter (%lld max), %lld feval, %.9g diff (%.9g tol)\n", iter, maxiter,
          o.feval, improvement, tol);
  o.iter = iter;
  o.exceeded = maxiter != 0 && iter >= maxiter;
  return o;
}

// The residuals of one source the guards stopped early (see the header): the source alone,
// multiplied by the power of two that brings its sum of squares into [2^40, 2^42), solved, and
// divided by the power again. Returns false when the solve used all maxiter() steps.
bool solveScaled(const std::vector<FeIndex>& fes, const std::vector<size_t>& order,
                 const std::vector<double>& w, const std::vector<double>& source, double tol,
                 long long maxiter, std::vector<double>* out) {
  const double floorSs = std::ldexp(1.0, 40);
  const double ss = wdot(source, source, w);
  double scale = 1.0;
  while (ss > 0.0 && ss * scale * scale < floorSs) scale *= 2.0;
  Columns one(1, source);
  for (double& v : one[0]) v *= scale;
  const SolveOutcome o = conjugateGradient(fes, order, w, &one, tol, maxiter);
  for (double& v : one[0]) v /= scale;
  *out = std::move(one[0]);
  return !o.exceeded;
}

}  // namespace

ojson gtHdfeRun(const eval::ParsedCommand& parsed, SessionState& session,
                const std::vector<std::string>& head) {
  // r() as it was before the command: a failed gstats leaves it, and the inner commands below
  // (the weight's scratch column, the targets' writes) must not leave theirs in its place.
  const auto rValuesBefore = session.eval.rValues;
  const auto rStringsBefore = session.eval.rStrings;
  const auto rMatricesBefore = session.eval.rMatrices;
  const auto rCmdBefore = session.eval.rDeclaredCmd;
  const auto rNamesBefore = session.eval.rDeclaredNames;
  std::string absorb, prefix, algorithm, method;
  std::vector<std::string> genNames;
  bool replace = false, absorbMissing = false, traceIter = false, noInit = false;
  double tol = 1e-8, maxIterIn = 100000;
  auto notImplemented = [](const std::string& what, const std::string& tag) {
    return ojson(eval::unsupportedCommand(what, std::nullopt, std::nullopt,
                                          "refused:gstats_hdfe_" + tag,
                                          eval::UnsupportedCommandKind::kNotImplemented));
  };
  if (wkindOf(parsed) == "iw") return rcErr("iweight not allowed", 101);
  for (const auto& kv : parsed.opts) {
    const std::string& k = kv.first;
    const std::string v = kv.second.isBool ? std::string() : strutil::trim(kv.second.strValue);
    if (k == "absorb") absorb = v;
    else if (k == "gen" || k == "generate") genNames = splitWs(v);
    else if (k == "prefix") prefix = v;
    else if (k == "replace") replace = true;
    else if (k == "absorbmissing") absorbMissing = true;
    else if (k == "traceiter") traceIter = true;
    else if (k == "noinit") noInit = true;
    else if (k == "algorithm") algorithm = v;
    else if (k == "method") method = v;
    else if (k == "tolerance" && !parseDoubleStrict(v, &tol))
      return rcErr("option tolerance() incorrectly specified", 198);
    else if (k == "maxiter" && v != "." && !parseDoubleStrict(v, &maxIterIn))
      return rcErr("option maxiter() incorrectly specified", 198);
    else if (k == "maxiter" && v == ".") maxIterIn = kMiss;
    else if (k == "by") return notImplemented("gstats hdfe, by()", "by");
    else if (k == "standardize") return notImplemented("gstats hdfe, standardize", "standardize");
    else if (k == "matasave" || k == "matasavename")
      return notImplemented("gstats hdfe, matasave", "matasave");
  }
  if (absorb.empty()) return rcErr("option absorb() required", 198);
  // gtools' order of checks: algorithm() and method() are one option; maxiter() is at least 1
  // ("." is no limit, a fraction is floored); the algorithm is one of its names.
  if (!algorithm.empty() && !method.empty())
    return rcErr("gstats_hdfe: method() is an alias for algorithm(); specify only one", 198);
  if (!method.empty()) algorithm = method;
  if (algorithm.empty()) algorithm = "cg";
  if (!std::isnan(maxIterIn) && maxIterIn < 1)
    return rcErr("gstats_hdfe: maxiter() must be >= 1", 198);
  const long long maxIter = std::isnan(maxIterIn) ? 0 : static_cast<long long>(std::floor(maxIterIn));
  const std::string alg = lowerStr(algorithm);
  std::string algName;
  if (alg == "map") algName = "map";
  else if (alg == "squarem") algName = "squarem";
  else if (alg == "conjugate gradient" || alg == "conjugate_gradient" || alg == "cg") algName = "cg";
  else if (alg == "irons and tuck" || alg == "irons tuck" || alg == "irons_tuck" || alg == "it")
    algName = "it";
  else if (alg == "bit" || alg == "berge_it" || alg == "berge it") algName = "bit";
  else return rcErr("gstats_hdfe: method() must be one of: map, squarem, cg, it", 198);
  // absorb() is a varlist (gtools reads it in its syntax line, before the checks above); a
  // variable named twice is absorbed twice, with gtools' warning.
  std::vector<std::string> absorbVars;
  if (auto e = resolveVars(session, splitWs(absorb), &absorbVars)) return *e;
  ojson notes = ojson::array();
  if (std::set<std::string>(absorbVars.begin(), absorbVars.end()).size() < absorbVars.size())
    notes.push_back(displayBlock("warning: duplicate variables in absorb()"));
  // After the warning, a refusal is drawn below it.
  auto withNotes = [&](ojson e) {
    if (notes.empty()) return e;
    ojson all = notes;
    all.push_back(std::move(e));
    return all;
  };
  // Sources and targets: `target=source ...`, or sources with gen()/prefix()/replace.
  std::vector<std::string> sources, targets;
  {
    std::string text;
    for (const auto& w : head) text += (text.empty() ? "" : " ") + w;
    std::vector<std::string> toks;
    for (size_t p = 0; p < text.size();) {
      while (p < text.size() && text[p] == ' ') ++p;
      if (p >= text.size()) break;
      size_t e = p;
      while (e < text.size() && text[e] != ' ') ++e;
      toks.push_back(text.substr(p, e - p));
      p = e;
    }
    for (size_t i = 0; i < toks.size(); ++i) {
      std::string t = toks[i];
      std::string target;
      if (t.find('=') != std::string::npos) {
        target = t.substr(0, t.find('='));
        t = t.substr(t.find('=') + 1);
        if (t.empty() && i + 1 < toks.size()) t = toks[++i];
      } else if (i + 1 < toks.size() && toks[i + 1] == "=") {
        target = t;
        i += 2;
        t = i < toks.size() ? toks[i] : std::string();
      }
      std::vector<std::string> v;
      if (auto e = resolveVars(session, {t}, &v)) return withNotes(*e);
      for (const auto& s : v) {
        sources.push_back(s);
        targets.push_back(target);
      }
    }
  }
  if (sources.empty()) return withNotes(rcErr("varlist required", 100));
  // gtools' target rules: target=source (a source without a target is its own target), gen(),
  // prefix() (with target=source it names the targets that are their own source) or replace.
  const bool clist = std::any_of(targets.begin(), targets.end(), [](const std::string& t) { return !t.empty(); });
  if (!clist && genNames.empty() && prefix.empty() && !replace)
    return withNotes(rcErr("gstats_hdfe: No targets specified and no replace.", 198));
  if (clist && !genNames.empty())
    return withNotes(
        rcErr("gstats_hdfe: Cannot specify both generate() and target=source syntax", 198));
  for (size_t i = 0; i < sources.size(); ++i) {
    if (clist) {
      if (targets[i].empty()) targets[i] = sources[i];
      if (!prefix.empty() && targets[i] == sources[i]) targets[i] = prefix + sources[i];
    } else if (!genNames.empty()) {
      targets[i] = i < genNames.size() ? genNames[i] : std::string();
    } else {
      targets[i] = prefix + sources[i];
    }
  }
  if (!clist && !genNames.empty() && genNames.size() != sources.size())
    return withNotes(rcErr("gstats_hdfe: parsing error (inconsistent number of inputs)", 198));
  for (size_t i = 0; i < targets.size(); ++i)
    if (columnExists(session, targets[i]) && !replace)
      return withNotes(rcErr("Variable " + targets[i] + " exists with no replace.", 198));
  {
    std::set<std::string> seen;
    for (const auto& s0 : sources)
      if (!seen.insert(s0).second)
        return withNotes(rcErr("gstats_hdfe: Repeat sources not allowed", 198));
  }
  GtSample s;
  if (auto e = gtBuildSample(session, parsed, {}, &s)) return withNotes(*e);
  Datastore* ds = session.datastore();
  std::vector<std::vector<double>> x;
  for (const auto& v : sources) {
    if (ds->dtype(v) != "f64")
      return withNotes(rcErr("'" + v + "' found where numeric variable expected", 7));
    x.push_back(columnDoubles(*ds, v));
  }
  std::vector<KeyCol> akeys;
  for (const auto& a : absorbVars) akeys.push_back(readKeyCol(*ds, a));
  std::vector<size_t> rows;
  for (size_t r = 0; r < s.use.size(); ++r) {
    if (!s.use[r]) continue;
    bool ok = true;
    for (const auto& c : x) ok = ok && !std::isnan(c[r]);
    for (const auto& k : akeys) ok = ok && (absorbMissing || !keyMissing(k, r));
    if (ok) rows.push_back(r);
  }
  const size_t n = rows.size();
  std::vector<double> w(n);
  for (size_t i = 0; i < n; ++i) w[i] = s.w[rows[i]];
  std::vector<FeIndex> fes;
  for (const auto& k : akeys) {
    FeIndex f;
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return keyCompare(k, rows[a], rows[b]) < 0; });
    f.level.assign(n, 0);
    for (size_t j = 0; j < n; ++j) {
      if (j == 0 || keyCompare(k, rows[order[j - 1]], rows[order[j]]) != 0) {
        ++f.nLevels;
        f.wsum.push_back(0.0);
      }
      f.level[order[j]] = f.nLevels - 1;
      f.wsum.back() += w[order[j]];
    }
    fes.push_back(std::move(f));
  }
  // The sample's columns, solved together.
  Columns resid(x.size(), std::vector<double>(n));
  for (size_t j = 0; j < x.size(); ++j)
    for (size_t i = 0; i < n; ++i) resid[j][i] = x[j][rows[i]];
  long long iterOut = 1, fevalOut = 1;
  bool exceeded = false;
  ojson traceBlock;
  // The sweep order: fewest levels first, ties in absorb() order.
  std::vector<size_t> order(fes.size());
  for (size_t k = 0; k < order.size(); ++k) order[k] = k;
  std::stable_sort(order.begin(), order.end(),
                   [&](size_t a, size_t b) { return fes[a].nLevels < fes[b].nLevels; });
  std::vector<bool> earlySources;
  if (fes.size() == 1) {
    for (auto& y : resid) sweepOnce(fes[0], w, &y);
  } else if (fes.size() > 1) {
    if (algName != "cg")
      return withNotes(notImplemented("gstats hdfe, algorithm(" + algName + ")", "algorithm"));
    if (n > 0) {
      const SolveOutcome o = conjugateGradient(fes, order, w, &resid, tol, maxIter);
      iterOut = o.iter;
      fevalOut = o.feval;
      exceeded = o.exceeded;
      earlySources = o.early;
      if (traceIter) traceBlock = displayBlock(o.trace.substr(0, o.trace.size() - 1));
    }
  }
  // The second solve of the sources gtools' guards stopped early (see the header).
  if (!exceeded) {
    for (size_t j = 0; j < earlySources.size() && !exceeded; ++j) {
      if (!earlySources[j]) continue;
      std::vector<double> source(n);
      for (size_t i = 0; i < n; ++i) source[i] = x[j][rows[i]];
      if (!solveScaled(fes, order, w, source, tol, maxIter, &resid[j])) exceeded = true;
    }
  }
  // The targets as gtools makes them: an existing float or double target is written in place;
  // one of another type is dropped and made again with the source's type (float/double, else
  // the default type), holding the source's values when it is the source itself. Rows outside
  // the sample are missing unless noinit keeps the values the target holds by then. Using all
  // maxiter() steps writes nothing more: existing float/double targets keep their values, the
  // targets made anew hold missing (or the source's values), and gtools stops with r(430).
  for (size_t j = 0; j < sources.size(); ++j) {
    ds = session.datastore();
    const bool exists = columnExists(session, targets[j]);
    const std::string curType = exists ? storage::resolveReplaceType(session, targets[j]) : "";
    const bool inPlace = exists && (curType == "float" || curType == "double");
    if (exceeded && inPlace) continue;
    std::vector<double> out(s.use.size(), kMiss);
    if (inPlace || (exists && targets[j] == sources[j]))
      out = columnDoubles(*ds, inPlace ? targets[j] : sources[j]);
    if (!exceeded) {
      if (!noInit) std::fill(out.begin(), out.end(), kMiss);
      for (size_t i = 0; i < n; ++i) out[rows[i]] = resid[j][i];
    }
    const std::string srcType = storage::resolveReplaceType(session, sources[j]);
    const std::string newType = (srcType == "float" || srcType == "double")
                                    ? srcType
                                    : storage::resolveCreateType(session, "");
    if (inPlace) {
      if (auto e = writeTarget(session, targets[j], out, curType, "", "", false)) return *e;
      continue;
    }
    if (exists) dropColumns(session, {targets[j]});
    if (auto e = writeTarget(session, targets[j], out, newType,
                             newType == "double" ? "%10.0g" : "%9.0g", "")) return *e;
  }
  if (exceeded) {
    session.eval.rValues = rValuesBefore;
    session.eval.rStrings = rStringsBefore;
    session.eval.rMatrices = rMatricesBefore;
    session.eval.rDeclaredCmd = rCmdBefore;
    session.eval.rDeclaredNames = rNamesBefore;
    ojson blocks = notes;
    if (!traceBlock.is_null()) blocks.push_back(traceBlock);
    blocks.push_back(ojson(eval::errorBlock(
        "engine_error", "gstats_hdfe: maximum number of iterations exceeded; convergence not achieved",
        std::nullopt, std::nullopt, std::nullopt, "r(430)")));
    return blocks;
  }
  eval::replaceRClass(session.eval);
  session.eval.rValues.set("N", static_cast<double>(n));
  session.eval.rValues.set("J", n > 0 ? 1.0 : 0.0);
  session.eval.rValues.set("minJ", static_cast<double>(n));
  session.eval.rValues.set("maxJ", static_cast<double>(n));
  session.eval.rValues.set("iter", static_cast<double>(iterOut));
  session.eval.rValues.set("feval", static_cast<double>(fevalOut));
  session.eval.rStrings.set("algorithm", fes.size() == 1 ? "direct" : algName);
  eval::EvalMatrix m;
  m.data.push_back({});
  m.rownames.push_back("r1");
  for (size_t k = 0; k < fes.size(); ++k) {
    m.data[0].push_back(static_cast<double>(fes[k].nLevels));
    m.colnames.push_back("c" + std::to_string(k + 1));
  }
  m.gen = eval::nextStoreGeneration();
  session.eval.rMatrices.emplace_back("nabsorb", std::move(m));
  eval::declareRPosted(session.eval, "gstats",
                       {"N", "J", "minJ", "maxJ", "iter", "feval", "algorithm", "nabsorb"});
  std::vector<std::string> made;
  for (size_t j = 0; j < targets.size(); ++j)
    if (targets[j] != sources[j]) made.push_back(targets[j]);
  if (traceBlock.is_null() && notes.empty()) return mutationResult(session, "gen", made);
  ojson blocks = notes;
  if (!traceBlock.is_null()) blocks.push_back(traceBlock);
  blocks.push_back(mutationResult(session, "gen", made));
  return blocks;
}

}  // namespace piet::handlers::gtools_detail
