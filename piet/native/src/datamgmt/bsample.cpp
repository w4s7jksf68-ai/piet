// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "piet/handlers/observations.h"
#include "piet/dispatcher.h"  // dispatch(): cumul marks its if/in sample with generate

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <regex>
#include <ctime>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "data/frame_internal.h"  // canonical numeric storage rounding for recast
#include "data/missing.h"         // cumul's by() groups: each missing code is its own
#include "core/rng.h"         // Philox4x32-10, the engine's own counter-based RNG
#include "core/rng_mt64.h"    // Stata's session stream: bsample's fast path
#include "estimation/bsample_draws.h"    // the fast path's draw, shared with the bootstrap prefix
#include "core/rng_normal.h"  // uniform01 / normal_icdf (AS241) -- drawnorm
#include "io/win_compat.h"    // cecon::to_native_path / native_unlink
#include "piet/cobra_runner.h"
#include "piet/column_fetch.h"
#include "piet/datastore.h"
#include "piet/display_hardening.h"  // piet::fmtStataDefaultG — Stata's %9.0g default
#include "piet/eval/errors.h"
#include "piet/eval/pyvalue.h"  // pythonFloatRepr -- round-trippable CSV numerics
#include "piet/eval/session.h"
#include "piet/eval/tokenizer.h"
#include "piet/loops.h"
#include "piet/mutation_result.h"
#include "piet/scratch_seq.h"
#include "piet/session_state.h"
#include "piet/storage_type.h"  // FU-944: input's c(type) and float store
#include "piet/strutil.h"
#include "estimation/estimation_internal.h"  // esampleHeadMask / esampleRewriteHeadMask
#include "engine/scratch_columns.h"          // cumul's if/in restriction and weight columns
#include "dataset_shape_support.h"
#include "dataset_shape_options.h"

namespace piet::handlers {

using namespace dataset_shape_detail;

namespace {

// A one-column CSV of int64 values, for `cobra convert` to turn into an hbin.
//
// COPIED from writeIndexCsv in estimation/bootstrap_prefix.cpp, deliberately:
// that original lives in the ANONYMOUS namespace of its translation unit, so
// there is no declaration to reach, and the kRowIdx declared in
// estimation/resampling_prefix_internal.h is resample's own column name, not
// bsample's (see kRowIdx below). See dataset_shape_support.h's header comment
// for the hoist that is filed rather than done.
bool writeIndexCsv(const std::string& path, const std::string& colName,
                   const std::vector<int64_t>& vals) {
  std::ofstream f(cecon::to_native_path(path));
  if (!f) return false;
  f << colName << "\n";
  for (int64_t v : vals) f << v << "\n";
  f.flush();
  return static_cast<bool>(f);
}

// The row-index column bsample's index join keys on. Underscore-prefixed and
// long enough that it cannot collide with a user variable in practice; it never
// survives into the session's own dataset. (Copied alongside writeIndexCsv --
// same reason, and deliberately a DIFFERENT name from resample's `__piet_rs_row`
// so a leaked column can be attributed to the command that leaked it.)
constexpr const char* kRowIdx = "__piet_bs_row";

std::optional<ojson> refuseWeights(const eval::ParsedCommand& parsed, const std::string& verb) {
  if (parsed.weightType.has_value() && !parsed.weightType->empty()) {
    return ojson(eval::unsupportedOption(
        *parsed.weightType + "=" + parsed.weightVar.value_or(""),
        "`" + verb + "` does not take weights in this build; a weighted percentile is a "
        "different estimator, not a reweighting of this one."));
  }
  return std::nullopt;
}

}  // namespace

// ===========================================================================
// bsample
// ===========================================================================

// bsample.ado's fast path is taken when the whole argument parses as
// `[, weight(varname)]` with `weight` typed in full: no `#`, no if/in, no other
// option. It leaves r() alone; every other form counts the sample first, so
// r(N) is set (vs-stata bank: `bsample, weight(w)` posts no r(N), `bsample,
// w(w)` and `wei(w)` post r(N) 74 -- the same draw otherwise).
bool bsampleIsStataFastPath(const eval::ParsedCommand& parsed) {
  if (!parsed.varlist.empty()) return false;  // `bsample #` is the SRSWR path
  if (parsed.ifExpr.has_value() || parsed.inRange.has_value()) return false;
  for (const auto& [k, v] : parsed.opts) {
    if (k != "weight") return false;
    static const std::regex reFull(R"(,.*\bweight\s*\()", std::regex::icase);
    if (!std::regex_search(parsed.raw, reFull)) return false;
  }
  return true;
}

// One row's place in bsample.ado's sample layout: rows outside the if/in (or
// with a missing stratum) sort after the sample, then the strata.
struct BsGroupKey {
  bool out = false;
  std::vector<double> num;
  std::vector<std::string> str;
};

ojson runBsample(const eval::ParsedCommand& parsed, SessionState& session) {
  // strata() names variables that must exist whether or not this build draws within strata
  // (vs-stata bank: `bsample, strata(nosuchvar)` is r(111) "(error in option strata())").
  if (session.hasData())
    if (const auto strataText = optStr(parsed.opts, "strata")) {
      Datastore* sds = nullptr;
      try {
        sds = session.datastore();
      } catch (const std::exception&) {
      }
      if (sds != nullptr)
        for (std::istringstream words(*strataText); words;) {
          std::string nm;
          if (!(words >> nm)) break;
          if (!sds->has(nm))
            return rsErrorRc("variable " + nm + " not found\n(error in option strata())", 111);
        }
    }
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabBsample.known,
                                            kVocabBsample.unimplemented))
    return ojson(*err);
  if (auto w = refuseWeights(parsed, "bsample")) return *w;
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  const bool haveIf = parsed.ifExpr.has_value() && !parsed.ifExpr->empty();
  const bool haveIn = parsed.inRange.has_value() && !parsed.inRange->empty();

  // The if/in sample, as generate marks it (computed before anything is read,
  // since the scratch column passes through the dataset).
  std::vector<double> inSample;
  if (haveIf || haveIn) {
    std::string qualifier;
    if (haveIf) qualifier += " if " + *parsed.ifExpr;
    if (haveIn) qualifier += " in " + *parsed.inRange;
    ScratchColumns scratch(session);
    std::string col;
    if (auto failed = scratch.add("1", qualifier, &col)) return *failed;
    inSample = scratch.values(col);
  }

  Datastore* ds = nullptr;
  try {
    ds = session.datastore();
  } catch (const std::exception& e) {
    return rsError(std::string("bsample: ") + e.what(), "data_io");
  }
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  const int64_t n = ds->nRows();
  if (n == 0) return rsErrorRc("bsample: no observations", 2000);

  const std::optional<std::string> clusterOpt = optStr(parsed.opts, "cluster");
  const std::optional<std::string> idclusterOpt = optStr(parsed.opts, "idcluster");
  if (idclusterOpt.has_value() && !clusterOpt.has_value())
    return rsSyntax("bsample: idcluster() requires cluster()");

  if (ds->has(kRowIdx))
    return rsError("bsample: the scratch column " + std::string(kRowIdx) +
                   " already exists in this dataset; rename it and retry.");
  // idcluster(): an existing variable of that name is replaced (bsample.ado:
  // `capture confirm new variable` / `confirm variable` / `drop`); vs-stata bank
  // `bsample, cluster(rep78) idcluster(mpg)` rc 0, k 12.
  bool dropOldId = false;
  if (idclusterOpt.has_value()) {
    if (ds->has(*idclusterOpt)) {
      dropOldId = true;
    } else {
      ojson guard = newVarGuard(session, "bsample", *idclusterOpt);
      if (!guard.is_null()) return guard;
    }
  }

  // bsample.ado (StataBE 19.5). Without cluster() and without `#` the fast path
  // (no r() is touched); otherwise `count if touse` runs first, so r(N) is the
  // number of observations drawn from.
  //  - `#`: SRSWR -- the fast path's draw, then one more uniform per resampled row
  //    in that order, the rows sorted by it and the first # kept. # must be a
  //    whole number in 1.._N (r(198) / r(498)).
  //  - cluster(var): the data sorted by the cluster (stable; every missing value
  //    of one kind is one cluster, sorted last), the clusters numbered 1..G
  //    (G = 1 is r(460)), and ClustSRSWR's draw (bsdraw::clustSrswr, shared with
  //    the bootstrap prefix). idcluster(): NewClustID -- the data ordered by
  //    (cluster, copy, row) and each (cluster, copy) numbered 1, 2, ...
  //    `#` below G with cluster() draws again (NewClustID's random order): not
  //    implemented, refused by name.
  std::vector<int64_t> idx;        // 1-based input rows, in the result's row order
  std::vector<char> isCopy;        // rows `expand` created: outside e(sample)
  std::vector<int64_t> idcluster;  // idcluster(): the new cluster number of each row
  long long nsamp = -1;
  if (!parsed.varlist.empty()) {
    double want = 0;
    if (!parseStrictDouble(parsed.varlist[0], &want))
      return rsErrorRc("expression: " + parsed.varlist[0] + ": is not an integer", 198);
    if (std::fabs(want - std::trunc(want)) >= 1e-7)
      return rsErrorRc("expression: " + parsed.varlist[0] + ": is not an integer", 198);
    if (want <= 0) return rsErrorRc("resample size must be greater than zero", 498);
    nsamp = static_cast<long long>(std::llround(want));
  }
  const bool fast = bsampleIsStataFastPath(parsed);
  const std::optional<std::string> strataOpt = optStr(parsed.opts, "strata");
  const std::optional<std::string> weightOpt = optStr(parsed.opts, "weight");
  int64_t nSample = n;                     // r(N): the observations drawn from
  std::string weightVar;                   // weight(): the variable that receives the counts
  std::vector<double> weightCounts;        // ... one per result row
  if (clusterOpt.has_value() &&
      (weightOpt.has_value() || haveIf || haveIn || (strataOpt.has_value() && nsamp >= 0))) {
    return ojson(eval::unsupportedOption(
        "bsample, cluster() with weight(), if or in (or # with strata())",
        "the clustered draw with weights, on a subsample, or of fewer clusters within strata is "
        "not implemented in this version of PIET; bsample, cluster() [strata()] over the whole "
        "dataset is."));
  }
  if (!clusterOpt.has_value() &&
      (strataOpt.has_value() || weightOpt.has_value() || haveIf || haveIn)) {
    // bsample.ado's SRSWR / StrSRSWR. The rows are ordered (stably) with the
    // sample first and then by the strata; every row draws a target in
    // 1..m (m = the sample size, or its stratum's size) and then every row a
    // key, in that order. Within each stratum the rows sorted by (target, key)
    // form runs; the last row of a run stands for its target and is taken as
    // many times as the run is long.
    std::vector<std::string> strataVars;
    if (strataOpt.has_value()) {
      auto vr = loops::expandVarlist(*strataOpt, session);
      if (vr.isError) return vr.error;
      strataVars = vr.tokens;
      if (auto bad = loops::checkKnownVarlist(strataVars, session)) return *bad;
    }
    if (weightOpt.has_value()) {
      std::vector<std::string> w = {strutil::trim(*weightOpt)};
      if (auto bad = loops::checkKnownVarlist(w, session)) return *bad;
      weightVar = w[0];
      if (ds->dtype(weightVar) == "factor") return rsErrorRc("type mismatch", 109);
      if (nsamp >= 0 && strataOpt.has_value())
        return ojson(eval::unsupportedOption(
            "bsample #, weight()",
            "a resample smaller than the sample with weight() redistributes the counts with a "
            "further draw that this version of PIET does not reproduce."));
    }
    std::vector<BsGroupKey> key(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i) {
      BsGroupKey& k = key[static_cast<size_t>(i)];
      k.out = !inSample.empty() && std::isnan(inSample[static_cast<size_t>(i)]);
      for (const auto& sv : strataVars) {
        const cecon::Column& c = ds->col(sv);
        if (c.dtype == cecon::DType::Factor) {
          const int32_t code = c.codes()[i];
          std::string v = (code >= 0 && static_cast<size_t>(code) < c.levels.size())
                              ? c.levels[static_cast<size_t>(code)]
                              : std::string();
          if (v.empty()) k.out = true;
          k.str.push_back(v);
          k.num.push_back(0.0);
        } else {
          const double v = c.f64()[i];
          if (std::isnan(v)) k.out = true;
          k.num.push_back(v);
          k.str.emplace_back();
        }
      }
    }
    auto cmpKey = [&](const BsGroupKey& a, const BsGroupKey& b) -> int {
      if (a.out != b.out) return a.out ? 1 : -1;
      for (size_t j = 0; j < a.num.size(); ++j) {
        if (!a.str[j].empty() || !b.str[j].empty()) {
          if (a.str[j] != b.str[j]) return a.str[j] < b.str[j] ? -1 : 1;
          continue;
        }
        const int c = cecon::stata_cmp(a.num[j], b.num[j]);
        if (c != 0) return c;
      }
      return 0;
    };
    std::vector<int64_t> order(static_cast<size_t>(n));
    std::iota(order.begin(), order.end(), int64_t{0});
    std::stable_sort(order.begin(), order.end(), [&](int64_t a, int64_t b) {
      return cmpKey(key[static_cast<size_t>(a)], key[static_cast<size_t>(b)]) < 0;
    });
    int64_t nmax = 0;
    for (const auto& k : key) nmax += k.out ? 0 : 1;
    nSample = nmax;
    if (nmax == 0) return rsErrorRc("no observations", 2000);
    // Groups: without strata, the sample is one group and the rows outside it
    // are not drawn from; with strata, every (sample, stratum) run is a group.
    std::vector<std::pair<size_t, size_t>> groups;  // [begin, end) over `order`
    if (strataVars.empty()) {
      groups.emplace_back(0, static_cast<size_t>(nmax));
    } else {
      size_t b = 0;
      for (size_t q = 1; q <= order.size(); ++q) {
        if (q == order.size() ||
            cmpKey(key[static_cast<size_t>(order[q])], key[static_cast<size_t>(order[b])]) != 0) {
          groups.emplace_back(b, q);
          b = q;
        }
      }
    }
    if (nsamp >= 0) {
      if (strataVars.empty() && nsamp > nmax)
        return rsErrorRc("resample size must not be greater than number of observations", 498);
      for (const auto& [b, e] : groups) {
        if (key[static_cast<size_t>(order[b])].out) continue;
        if (static_cast<int64_t>(e - b) < nsamp)
          return rsErrorRc("resample sizes must not be greater than number of observations "
                           "with strata",
                           498);
      }
    }
    // Draws: a target for every row in layout order, then a key for every row.
    std::vector<size_t> groupOf(order.size(), std::numeric_limits<size_t>::max());
    for (size_t gi = 0; gi < groups.size(); ++gi)
      for (size_t q = groups[gi].first; q < groups[gi].second; ++q) groupOf[q] = gi;
    cecon::Mt64& g = session.seed.stream();
    std::vector<int64_t> target(order.size());
    std::vector<double> keyDraw(order.size());
    for (size_t q = 0; q < order.size(); ++q) {
      const int64_t m = strataVars.empty() ? nmax
                                           : static_cast<int64_t>(groups[groupOf[q]].second -
                                                                  groups[groupOf[q]].first);
      target[q] = bsdraw::detail::stataUnitTarget(g.runiform(), m);
    }
    for (size_t q = 0; q < order.size(); ++q) keyDraw[q] = g.runiform();
    // Within each group: positions by (target, key); run counts.
    std::vector<size_t> layout;          // positions (into order) of the sorted data
    std::vector<int64_t> count;          // per layout row: run size on the run's last row, else 0
    std::vector<size_t> layoutGroup;
    size_t covered = 0;
    for (size_t gi = 0; gi < groups.size(); ++gi) {
      const auto [b, e] = groups[gi];
      for (; covered < b; ++covered) {  // rows outside every group keep their place
        layout.push_back(covered);
        count.push_back(0);
        layoutGroup.push_back(std::numeric_limits<size_t>::max());
      }
      std::vector<size_t> pos;
      for (size_t q = b; q < e; ++q) pos.push_back(q);
      std::stable_sort(pos.begin(), pos.end(), [&](size_t x, size_t y) {
        if (target[x] != target[y]) return target[x] < target[y];
        return keyDraw[x] < keyDraw[y];
      });
      for (size_t t = 0; t < pos.size(); ++t) {
        int64_t run = 1;
        size_t u = t;
        while (u > 0 && target[pos[u - 1]] == target[pos[t]]) {
          --u;
          ++run;
        }
        const bool last = t + 1 == pos.size() || target[pos[t + 1]] != target[pos[t]];
        layout.push_back(pos[t]);
        count.push_back(last ? run : 0);
        layoutGroup.push_back(gi);
      }
      covered = e;
    }
    for (; covered < order.size(); ++covered) {
      layout.push_back(covered);
      count.push_back(0);
      layoutGroup.push_back(std::numeric_limits<size_t>::max());
    }
    if (!weightVar.empty() && nsamp >= 0 && nsamp != nSample) {
      // `bsample #, weight()` below the sample size (SRSWR): each run's count
      // is expanded into that many units -- the run's last row, then, after
      // the whole data, the copies row by row -- every unit draws one more
      // uniform in that order, and the # smallest are kept; a row's weight is
      // how many of its units were kept. The rows stay in the sorted layout
      // (vs-stata bank 1cafeba755211e00 `bsample 3, weight(w)` on ids 1-5,
      // seed 3: ids 2 4 5 1 3 with weights 1 0 0 0 2).
      std::vector<size_t> unitRow;  // the layout row each unit belongs to
      for (size_t r = 0; r < layout.size(); ++r)
        if (count[r] > 0) unitRow.push_back(r);
      for (size_t r = 0; r < layout.size(); ++r)
        for (int64_t c = 1; c < count[r]; ++c) unitRow.push_back(r);
      std::vector<double> u(unitRow.size());
      for (auto& x : u) x = g.runiform();
      std::vector<size_t> ordU(unitRow.size());
      std::iota(ordU.begin(), ordU.end(), size_t{0});
      std::stable_sort(ordU.begin(), ordU.end(), [&](size_t a, size_t b) { return u[a] < u[b]; });
      std::vector<double> keptOf(layout.size(), 0.0);
      for (size_t k = 0; k < ordU.size() && static_cast<long long>(k) < nsamp; ++k)
        keptOf[unitRow[ordU[k]]] += 1.0;
      for (size_t r = 0; r < layout.size(); ++r) {
        const size_t q = layout[r];
        idx.push_back(order[q] + 1);
        isCopy.push_back(0);
        const bool outRow = key[static_cast<size_t>(order[q])].out;
        weightCounts.push_back(outRow ? 0.0 : keptOf[r]);
      }
    } else if (!weightVar.empty()) {
      // weight(): every row stays, in the sorted layout, carrying its count;
      // a row outside the sample carries 0.
      for (size_t r = 0; r < layout.size(); ++r) {
        const size_t q = layout[r];
        idx.push_back(order[q] + 1);
        isCopy.push_back(0);
        const bool outRow = key[static_cast<size_t>(order[q])].out;
        weightCounts.push_back(outRow ? 0.0 : static_cast<double>(count[r]));
      }
    } else {
      // Keep each run's last row, then append the extra copies (expand's
      // order: after the whole kept data, row by row).
      std::vector<size_t> keptQ;
      std::vector<int64_t> keptCount;
      std::vector<size_t> keptGroup;
      for (size_t r = 0; r < layout.size(); ++r) {
        if (count[r] <= 0) continue;
        keptQ.push_back(layout[r]);
        keptCount.push_back(count[r]);
        keptGroup.push_back(layoutGroup[r]);
      }
      // Without strata the rows outside the sample are dropped; with strata a
      // stratum of rows outside the sample is resampled like any other here
      // (its draws are consumed) and dropped by the second draw below.
      std::vector<size_t> rowsQ, rowsGroup;
      std::vector<char> rowsCopy;
      for (size_t k = 0; k < keptQ.size(); ++k) {
        rowsQ.push_back(keptQ[k]);
        rowsGroup.push_back(keptGroup[k]);
        rowsCopy.push_back(0);
      }
      for (size_t k = 0; k < keptQ.size(); ++k)
        for (int64_t c = 1; c < keptCount[k]; ++c) {
          rowsQ.push_back(keptQ[k]);
          rowsGroup.push_back(keptGroup[k]);
          rowsCopy.push_back(1);
        }
      // The second draw. Without strata it is skipped when # is the sample
      // size (the resample already has # rows). With strata the test that
      // would skip it -- every in-sample stratum already holds # rows -- runs
      // `by` over the expanded data, whose copies were appended at the end,
      // so the data are no longer sorted, the test fails, and the draw is
      // always taken; without # each stratum keeps all its rows, only
      // reordered, and the strata outside the sample are dropped. Bank cells
      // 27e934b43d3a605b and acde5de77838eaee (`bsample, strata()`): Stata's
      // saved data are sorted by stratum in the second draw's order, not in
      // the kept-rows-then-copies order of the first.
      const bool secondDraw =
          strataVars.empty() ? (nsamp >= 0 && nsamp != nmax) : true;
      if (secondDraw) {
        // One more uniform per row in this order, the rows sorted by
        // (group, it), and the first # (without #: all) of each sample group
        // kept.
        std::vector<double> w(rowsQ.size());
        for (auto& x : w) x = g.runiform();
        std::vector<size_t> ord(rowsQ.size());
        std::iota(ord.begin(), ord.end(), size_t{0});
        std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) {
          if (rowsGroup[a] != rowsGroup[b]) return rowsGroup[a] < rowsGroup[b];
          return w[a] < w[b];
        });
        std::map<size_t, int64_t> taken;
        std::vector<size_t> q2, g2;
        std::vector<char> c2;
        for (size_t k : ord) {
          const size_t gi = rowsGroup[k];
          if (key[static_cast<size_t>(order[rowsQ[k]])].out) continue;  // keep if touse
          const int64_t limit =
              nsamp >= 0 ? nsamp
                         : static_cast<int64_t>(groups[gi].second - groups[gi].first);
          if (taken[gi]++ >= limit) continue;
          q2.push_back(rowsQ[k]);
          g2.push_back(gi);
          c2.push_back(rowsCopy[k]);
        }
        rowsQ.swap(q2);
        rowsGroup.swap(g2);
        rowsCopy.swap(c2);
      }
      for (size_t k = 0; k < rowsQ.size(); ++k) {
        idx.push_back(order[rowsQ[k]] + 1);
        isCopy.push_back(rowsCopy[k]);
      }
    }
  } else if (!clusterOpt.has_value()) {
    if (nsamp > n)
      return rsErrorRc("resample size must not be greater than number of observations", 498);
    int64_t nKept = 0;
    std::vector<int64_t> rows = bsdraw::srswrFast(session.seed.stream(), n, &nKept);
    std::vector<char> copy(rows.size(), 0);
    for (size_t i = static_cast<size_t>(nKept); i < rows.size(); ++i) copy[i] = 1;
    if (nsamp >= 0 && nsamp != n) {
      std::vector<double> w(rows.size());
      for (auto& x : w) x = session.seed.stream().runiform();
      std::vector<size_t> ord(rows.size());
      std::iota(ord.begin(), ord.end(), size_t{0});
      std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return w[a] < w[b]; });
      ord.resize(static_cast<size_t>(nsamp));
      std::vector<int64_t> r2;
      std::vector<char> c2;
      for (size_t k : ord) {
        r2.push_back(rows[k]);
        c2.push_back(copy[k]);
      }
      rows.swap(r2);
      copy.swap(c2);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
      idx.push_back(rows[i] + 1);
      isCopy.push_back(copy[i]);
    }
  } else {
    const std::vector<std::string> cvars = splitWs(*clusterOpt);
    if (cvars.size() != 1)
      return rsError("bsample: this build clusters on ONE variable; cluster(" + *clusterOpt +
                         ") names " + std::to_string(cvars.size()) + ".",
                     "unimplemented");
    const std::string& cv = cvars[0];
    if (!ds->has(cv)) return rsErrorRc("variable " + cv + " not found", 111);
    const cecon::Column& c = ds->col(cv);
    const bool isStr = c.dtype == cecon::DType::Factor;
    auto strOf = [&](int64_t i) -> std::string {
      const int32_t code = c.codes()[i];
      return (code >= 0 && static_cast<size_t>(code) < c.levels.size())
                 ? c.levels[static_cast<size_t>(code)]
                 : std::string();
    };
    auto cmp = [&](int64_t a, int64_t b) -> int {
      if (isStr) {
        const std::string sa = strOf(a), sb = strOf(b);
        return sa < sb ? -1 : (sb < sa ? 1 : 0);
      }
      return cecon::stata_cmp(c.f64()[a], c.f64()[b]);
    };
    if (strataOpt.has_value()) {
      // StrClustSRSWR (bsample.ado; vs-stata bank 70d3dd586408e5f4 `bsample,
      // strata(foreign) cluster(rep78) idcluster(nid)`): the data sorted (stably)
      // by stratum then cluster; within each stratum the clusters numbered
      // 1..nc, and the stratum's first nc rows each draw a target cluster
      // int(u*nc+1), then each a key -- both passes in data order over all
      // strata. Within the stratum those nc draws sorted by (target, key, row)
      // form runs; the run counts sit on each run's last place (0 elsewhere),
      // and cluster c is taken as many times as the count at the place where
      // the c-th sorted draw's own row stood. The kept rows stay in that
      // sorted order (the draw rows first, then the rest by row), copies after;
      // idcluster() numbers every (stratum, cluster, copy) 1, 2, ... in
      // stratum, cluster, copy order, which is also the order the data take.
      auto sv = loops::expandVarlist(*strataOpt, session);
      if (sv.isError) return sv.error;
      if (auto bad = loops::checkKnownVarlist(sv.tokens, session)) return *bad;
      ds = session.datastore();
      if (ds == nullptr) return ojson(eval::noDataLoaded());
      const std::vector<std::string> strataVars = sv.tokens;
      auto strCell = [&](const cecon::Column& col, int64_t i) {
        const int32_t code = col.codes()[i];
        return (code >= 0 && static_cast<size_t>(code) < col.levels.size())
                   ? col.levels[static_cast<size_t>(code)]
                   : std::string();
      };
      auto cmpStrata = [&](int64_t a, int64_t b) -> int {
        for (const auto& s : strataVars) {
          const cecon::Column& col = ds->col(s);
          if (col.dtype == cecon::DType::Factor) {
            const std::string x = strCell(col, a), y = strCell(col, b);
            if (x != y) return x < y ? -1 : 1;
          } else {
            const int ccmp = cecon::stata_cmp(col.f64()[a], col.f64()[b]);
            if (ccmp != 0) return ccmp;
          }
        }
        return 0;
      };
      for (const auto& s : strataVars) {  // markout strata (strok): none here may be missing
        const cecon::Column& col = ds->col(s);
        for (int64_t i = 0; i < n; ++i)
          if (col.dtype == cecon::DType::Factor ? strCell(col, i).empty() : std::isnan(col.f64()[i]))
            return ojson(eval::unsupportedOption(
                "bsample, strata() with missing strata",
                "observations with a missing stratum leave bsample's sample; that subsample "
                "draw is not implemented in this version of PIET."));
      }
      const cecon::Column& cc = ds->col(cv);
      const bool cStr = cc.dtype == cecon::DType::Factor;
      auto cmpCluster = [&](int64_t a, int64_t b) -> int {
        if (cStr) {
          const std::string x = strCell(cc, a), y = strCell(cc, b);
          return x < y ? -1 : (y < x ? 1 : 0);
        }
        return cecon::stata_cmp(cc.f64()[a], cc.f64()[b]);
      };
      std::vector<int64_t> S(static_cast<size_t>(n));
      std::iota(S.begin(), S.end(), int64_t{0});
      std::stable_sort(S.begin(), S.end(), [&](int64_t a, int64_t b) {
        const int s = cmpStrata(a, b);
        if (s != 0) return s < 0;
        return cmpCluster(a, b) < 0;
      });
      struct Grp {
        size_t b, e;     // [b, e) over S
        int64_t nc = 0;  // clusters
      };
      std::vector<Grp> grps;
      std::vector<int64_t> clidS(S.size(), 0);  // cluster number within the stratum, per S place
      for (size_t q = 0; q < S.size();) {
        size_t e = q + 1;
        while (e < S.size() && cmpStrata(S[e], S[q]) == 0) ++e;
        Grp gr{q, e, 0};
        for (size_t t = q; t < e; ++t) {
          if (t == q || cmpCluster(S[t], S[t - 1]) != 0) ++gr.nc;
          clidS[t] = gr.nc;
        }
        grps.push_back(gr);
        q = e;
      }
      for (const auto& gr : grps)
        if (gr.nc == 1) return rsErrorRc("singleton cluster detected", 460);
      cecon::Mt64& gst = session.seed.stream();
      std::vector<int64_t> target(S.size(), 0);
      std::vector<double> keyD(S.size(), 0.0);
      for (const auto& gr : grps)
        for (size_t t = gr.b; t < gr.e && static_cast<int64_t>(t - gr.b) < gr.nc; ++t)
          target[t] = bsdraw::detail::stataUnitTarget(gst.runiform(), gr.nc);
      for (const auto& gr : grps)
        for (size_t t = gr.b; t < gr.e && static_cast<int64_t>(t - gr.b) < gr.nc; ++t)
          keyD[t] = gst.runiform();
      std::vector<std::vector<int64_t>> mult(grps.size());
      std::vector<std::vector<size_t>> sortedPlaces(grps.size());  // S places in sorted order
      for (size_t gi = 0; gi < grps.size(); ++gi) {
        const Grp& gr = grps[gi];
        std::vector<size_t> pl;
        for (size_t t = gr.b; t < gr.b + static_cast<size_t>(gr.nc); ++t) pl.push_back(t);
        std::stable_sort(pl.begin(), pl.end(), [&](size_t x, size_t y) {
          if (target[x] != target[y]) return target[x] < target[y];
          if (keyD[x] != keyD[y]) return keyD[x] < keyD[y];
          return x < y;
        });
        const size_t nc = pl.size();
        std::vector<int64_t> runAt(nc, 0);  // the count on each sorted place
        for (size_t p = 0; p < nc; ++p) {
          int64_t run = 1;
          for (size_t u = p; u > 0 && target[pl[u - 1]] == target[pl[p]]; --u) ++run;
          const bool last = p + 1 == nc || target[pl[p + 1]] != target[pl[p]];
          runAt[p] = last ? run : 0;
        }
        mult[gi].assign(nc + 1, 0);
        for (size_t c = 1; c <= nc; ++c) {
          const size_t obsidOfC = pl[c - 1] - gr.b + 1;  // the c-th sorted draw's own place
          mult[gi][c] = runAt[obsidOfC - 1];
        }
        // the data's order after the draw sort: the draw rows sorted, then the rest
        sortedPlaces[gi] = pl;
        for (size_t t = gr.b + nc; t < gr.e; ++t) sortedPlaces[gi].push_back(t);
      }
      if (!idclusterOpt.has_value()) {
        std::vector<size_t> keptPlaces;
        std::vector<int64_t> keptMult;
        for (size_t gi = 0; gi < grps.size(); ++gi)
          for (size_t t : sortedPlaces[gi]) {
            const int64_t m = mult[gi][static_cast<size_t>(clidS[t])];
            if (m <= 0) continue;
            keptPlaces.push_back(t);
            keptMult.push_back(m);
          }
        for (size_t k = 0; k < keptPlaces.size(); ++k) {
          idx.push_back(S[keptPlaces[k]] + 1);
          isCopy.push_back(0);
        }
        for (size_t k = 0; k < keptPlaces.size(); ++k)
          for (int64_t c = 1; c < keptMult[k]; ++c) {
            idx.push_back(S[keptPlaces[k]] + 1);
            isCopy.push_back(1);
          }
      } else {
        int64_t id = 0;
        for (size_t gi = 0; gi < grps.size(); ++gi) {
          const Grp& gr = grps[gi];
          for (int64_t c = 1; c <= gr.nc; ++c) {
            const int64_t m = mult[gi][static_cast<size_t>(c)];
            for (int64_t k = 0; k < m; ++k) {
              ++id;
              for (size_t t = gr.b; t < gr.e; ++t) {
                if (clidS[t] != c) continue;
                idx.push_back(S[t] + 1);
                isCopy.push_back(k > 0 ? 1 : 0);
                idcluster.push_back(id);
              }
            }
          }
        }
      }
    } else {
    std::vector<int64_t> sorted(static_cast<size_t>(n));
    std::iota(sorted.begin(), sorted.end(), int64_t{0});
    std::stable_sort(sorted.begin(), sorted.end(),
                     [&](int64_t a, int64_t b) { return cmp(a, b) < 0; });
    std::vector<int64_t> clid(static_cast<size_t>(n), 0);
    int64_t G = 0;
    for (size_t q = 0; q < sorted.size(); ++q) {
      if (q == 0 || cmp(sorted[q], sorted[q - 1]) != 0) ++G;
      clid[q] = G;
    }
    if (G == 1) return rsErrorRc("singleton cluster detected", 460);
    if (nsamp > G) return rsErrorRc("resample size must not be greater than number of clusters", 498);
    if (nsamp >= 0 && nsamp != G)
      return ojson(eval::unsupportedOption(
          "bsample #, cluster()",
          "a resample of fewer clusters than the data holds orders the drawn clusters with a "
          "further draw (bsample.ado's NewClustID) that this build does not reproduce."));
    const std::vector<int64_t> pos = bsdraw::clustSrswr(session.seed.stream(), clid, G);
    std::vector<int64_t> mult(static_cast<size_t>(G) + 1, 0);
    {
      std::vector<int64_t> seen(static_cast<size_t>(n), 0);
      for (int64_t p : pos) ++seen[static_cast<size_t>(p)];
      for (int64_t q = 0; q < n; ++q)
        mult[static_cast<size_t>(clid[static_cast<size_t>(q)])] = std::max(
            mult[static_cast<size_t>(clid[static_cast<size_t>(q)])], seen[static_cast<size_t>(q)]);
    }
    if (!idclusterOpt.has_value()) {
      std::vector<int64_t> firstSeen(static_cast<size_t>(n), 0);
      for (int64_t p : pos) {
        idx.push_back(sorted[static_cast<size_t>(p)] + 1);
        isCopy.push_back(firstSeen[static_cast<size_t>(p)]++ > 0 ? 1 : 0);
      }
    } else {
      int64_t id = 0;
      size_t q0 = 0;
      while (q0 < sorted.size()) {
        size_t q1 = q0;
        while (q1 < sorted.size() && clid[q1] == clid[q0]) ++q1;
        const int64_t m = mult[static_cast<size_t>(clid[q0])];
        for (int64_t k = 0; k < m; ++k) {
          ++id;
          for (size_t q = q0; q < q1; ++q) {
            idx.push_back(sorted[q] + 1);
            isCopy.push_back(k > 0 ? 1 : 0);
            idcluster.push_back(id);
          }
        }
        q0 = q1;
      }
    }
    }  // the unstratified cluster draw
  }
  if (!fast) {
    eval::replaceRClass(session.eval);
    session.eval.rValues.set("N", static_cast<double>(nSample));
    eval::declareRPosted(session.eval, "bsample", {"N"});
  }

  if (dropOldId) {
    ojson dropped = runDrop({*idclusterOpt}, session);
    if (dropped.is_object() && dropped.value("type", std::string()) == "error") return dropped;
  }

  // Three steps, exactly the shape the bootstrap replicate in
  // estimation/bootstrap_prefix.cpp uses: stamp the base with a row index, convert the drawn indices to a
  // frame, m:1-join them back. `merge`'s default keeps using-only rows, which
  // would silently add every UNDRAWN observation to the resample, so the
  // using-only side is dropped explicitly.
  const std::string basePath = *session.currentHbin();
  const std::string baseIdx = nextPath(session.workdir(), "bsample_baseidx");
  if (auto err = runVerb({"eval", "--data", basePath, "--egen",
                          std::string(kRowIdx) + " = seq()", "--out", baseIdx}))
    return *err;
  // The steps below each mint scratch, which pushes the reclaim budget over and
  // makes these two -- the oldest at that moment -- the first eviction
  // candidates while they are still the thing being drawn from.
  SessionState::ScratchPin pin(session, {basePath, baseIdx});

  const std::string csv = nextPath(session.workdir(), "bsample_idx") + ".csv";
  registerScratchMint(csv);  // BUG-389
  if (!writeIndexCsv(csv, kRowIdx, idx)) {
    cecon::native_unlink(csv);
    return rsError("bsample: could not write the resample index (disk full or I/O error)",
                   "data_io");
  }
  const std::string idxHbin = nextPath(session.workdir(), "bsample_idxh");
  if (auto err = runVerb({"convert", "--data", csv, "--out", idxHbin, "--delim", ","})) return *err;

  std::string drawFrame = idxHbin;
  if (idclusterOpt.has_value()) {
    // The draw ORDINAL, which is what `idcluster()` means: two draws of the same
    // cluster must be distinguishable downstream.
    std::vector<std::string> cells;
    cells.reserve(idcluster.size());
    for (int64_t v : idcluster) cells.push_back(std::to_string(v));
    std::string withId;
    if (auto err = appendColumn(session, idxHbin, *idclusterOpt, cells, "f64", &withId))
      return *err;
    drawFrame = withId;
  }
  const std::string kWeightCol = "__piet_bs_wt";
  if (!weightVar.empty()) {
    std::vector<std::string> cells;
    cells.reserve(weightCounts.size());
    for (double v : weightCounts) cells.push_back(std::to_string(static_cast<long long>(v)));
    std::string withW;
    if (auto err = appendColumn(session, drawFrame, kWeightCol, cells, "f64", &withW)) return *err;
    drawFrame = withW;
  }

  const std::string merged = nextPath(session.workdir(), "bsample_merged");
  if (auto err = runVerb({"merge", "--data", drawFrame, "--using", baseIdx, "--type", "m:1",
                          "--key", kRowIdx, "--out", merged}))
    return *err;
  const std::string out = nextPath(session.workdir(), "bsample");
  if (auto err = runVerb({"eval", "--data", merged, "--keepif", "_merge!=2", "--drop", "_merge",
                          "--drop", kRowIdx, "--out", out}))
    return *err;
  session.load(out);
  if (auto bad = assertRowCount(session, "bsample", static_cast<int64_t>(idx.size()))) return *bad;
  {
    // e(sample) T2 (StataBE w2_esample_copies X2 `10|61|m0=20|m0_diff=10`): the
    // marker travels with each kept original row through the sort and keep, and
    // the rows `expand` creates are outside the sample (expand's rule,
    // runExpandIf). The merge carried the mask onto the copies; clear them.
    if (std::optional<std::vector<double>> cells = esampleHeadMask(session)) {
      bool any = false;
      for (size_t i = 0; i < cells->size() && i < isCopy.size(); ++i) {
        if (!isCopy[i]) continue;
        any = any || (*cells)[i] != 0.0;
        (*cells)[i] = 0.0;
      }
      if (any && !esampleRewriteHeadMask(session, *cells))
        return rsError("bsample: the sample was drawn, but the estimation-sample marker could "
                       "not be cleared on the expanded copies; e(sample) is not reliable until "
                       "the next estimation.");
    }
  }
  if (!weightVar.empty()) {
    // weight(): `replace` the variable with the counts (its type is kept, or
    // promoted as replace promotes).
    ojson rw = dispatch("quietly replace " + weightVar + " = " + kWeightCol, session);
    for (const auto& b : rw)
      if (b.is_object() && b.value("type", std::string()) == "error") return b;
    SessionState::TempDropScope quietDrop(session);
    ojson dw = dispatch("quietly drop " + kWeightCol, session);
    for (const auto& b : dw)
      if (b.is_object() && b.value("type", std::string()) == "error") return b;
  }
  if (idclusterOpt.has_value()) {
    // NewClustID: `gen byte` 0/1, then the running sum -- byte while the ids fit.
    int64_t top = 0;
    for (int64_t v : idcluster) top = std::max(top, v);
    session.varMeta[*idclusterOpt].stataType =
        top <= 100 ? std::string("byte") : (top <= 32740 ? std::string("int") : std::string("long"));
    session.implicitFloatVars.erase(*idclusterOpt);
  }
  return mutationResult(session, "bsample", idclusterOpt.has_value()
                                                ? std::vector<std::string>{*idclusterOpt}
                                                : std::vector<std::string>{});
}

}  // namespace piet::handlers
