// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "piet/handlers/observations.h"
#include "piet/handlers/variables.h"  // resolveByKeyNames: splitsample's varlist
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
#include <tuple>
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
#include "piet/loops.h"  // expandNumlist: splitsample's split() and values() are numlists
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

// ===========================================================================
// sample
// ===========================================================================

ojson runSample(const eval::ParsedCommand& parsed, SessionState& session) {
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabSample.known,
                                            kVocabSample.unimplemented))
    return ojson(*err);
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  if (parsed.varlist.empty())
    return rsSyntax("sample: syntax is `sample # [, count]` (# is a percent unless `count` is "
                    "given)");
  double amount = 0.0;
  if (!parseStrictDouble(parsed.varlist[0], &amount))
    return rsErrorRc("sample: `" + parsed.varlist[0] + "' found where number expected", 7);
  const bool byCount = hasFlag(parsed.opts, "count");
  const std::optional<std::string> byOpt = optStr(parsed.opts, "by");
  if (byOpt.has_value() && parsed.inRange.has_value() && !parsed.inRange->empty())
    return rsErrorRc("in may not be combined with by()", 190);

  Datastore* ds = nullptr;
  try {
    ds = session.datastore();
  } catch (const std::exception& e) {
    return rsError(std::string("sample: ") + e.what(), "data_io");
  }
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  const int64_t n = ds->nRows();

  // sample.ado's argument checks, in its order. A percent of 100, or a count that
  // reaches the number of observations in memory, leaves the data as it is and
  // posts nothing (the ado exits before it counts anything).
  if (byCount) {
    if (amount != std::floor(amount)) return rsErrorRc("sample: integer expected", 7);
    if (amount >= static_cast<double>(n)) return ojson::array();
    if (amount < 0) return rsErrorRc("sample: # must be 0 or positive with the count option", 198);
  } else {
    if (amount == 100.0) return ojson::array();
    if (amount < 0.0 || amount > 100.0)
      return rsErrorRc("sample: # must be between 0 and 100 and is interpreted as a percent unless "
                       "option count is also specified",
                       198);
  }

  std::vector<std::string> byVars;
  if (byOpt.has_value()) {
    byVars = splitWs(*byOpt);
    if (auto err = resolveByKeyNames(session, byVars)) return *err;
  }
  std::vector<char> inSample;
  if (auto err = ifInMask(session, parsed, &inSample)) return *err;
  ds = session.datastore();
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  int64_t nElig = 0;
  for (char t : inSample) nElig += t ? 1 : 0;
  // The ado's `quietly count if tokeep == 0` is the last count it runs: r(N) is the
  // number of observations the if/in qualifier leaves to sample from.
  eval::replaceRClass(session.eval);
  session.eval.rValues.set("N", static_cast<double>(nElig));
  eval::declareRPosted(session.eval, "sample", {"N"});
  if (nElig == 0) return ojson::array();

  // The groups of by(): each distinct combination of the by variables (a missing
  // value is its own level), counted over the observations the qualifier selects.
  // Group ids follow the groups' sort order (numbers ascending, then . .a ... .z;
  // strings bytewise), the order sample's sort puts them in.
  std::vector<int64_t> group(static_cast<size_t>(n), 0);
  if (!byVars.empty()) {
    using Part = std::tuple<int, double, std::string>;
    for (const auto& v : byVars)
      if (!ds->has(v)) return rsErrorRc("variable " + v + " not found", 111);
    std::vector<std::vector<Part>> keys(static_cast<size_t>(n));
    for (const auto& v : byVars) {
      const bool num = ds->dtype(v) == "f64";
      const std::vector<std::string> text = num ? std::vector<std::string>() : columnAsStrings(*ds, v);
      for (int64_t i = 0; i < n; ++i) {
        if (num) {
          const double x = ds->col(v).f64()[i];
          keys[static_cast<size_t>(i)].emplace_back(std::isnan(x) ? 1 + cecon::missing_kind(x) : 0,
                                                    std::isnan(x) ? 0.0 : x, std::string());
        } else {
          keys[static_cast<size_t>(i)].emplace_back(0, 0.0, text[static_cast<size_t>(i)]);
        }
      }
    }
    std::map<std::vector<Part>, int64_t> ids;
    for (const auto& k : keys) ids.emplace(k, 0);
    int64_t next = 0;
    for (auto& kv : ids) kv.second = next++;
    for (int64_t i = 0; i < n; ++i) group[static_cast<size_t>(i)] = ids[keys[static_cast<size_t>(i)]];
  }
  auto groupLess = [](int64_t a, int64_t b) { return a < b; };

  // sample.ado's draw (StataBE 19.5; every kept row matched Stata's saved after-
  // datasets for bank cells d5063e0df5c93ee6 `sample 30` and 2876e3b323fa4444
  // `sample 50, by(rep78)`): k double uniforms per row, drawn from the session's
  // stream column by column over ALL rows in their current order, with
  // k = max(2, ceil(ceil((2 ln N - ln(-ln(1 - pduplicates))) / ln 2 - 1) / 52))
  // and N the number to draw; the data are then sorted by (by(), eligible first,
  // u1, ..., uk) and each group keeps its first int(n_g * # / 100 + .5) eligible
  // rows (# with count). The data stay in that sorted order.
  double pdups = 1e-4;
  if (auto pd = optStrAny(parsed.opts, {"pduplicates", "pdu", "pdup", "pdupl", "pdupli",
                                        "pduplic", "pduplica", "pduplicat", "pduplicate"})) {
    if (!parseStrictDouble(strutil::trim(*pd), &pdups))
      return rsErrorRc("option pduplicates() incorrectly specified", 198);
  }
  const double nDraw = byCount ? amount : std::floor(static_cast<double>(nElig) * amount / 100.0 + 0.5);
  int64_t kU = 2;
  if (nDraw > 0) {
    const double d0 = std::log(-std::log1p(-pdups));
    const double d1 = std::ceil((2.0 * std::log(nDraw) - d0) / std::log(2.0) - 1.0);
    const double d2 = std::ceil(d1 / 52.0);
    if (std::isfinite(d2) && d2 > 2) kU = static_cast<int64_t>(d2);
  }
  std::vector<std::vector<double>> u(static_cast<size_t>(kU), std::vector<double>(static_cast<size_t>(n)));
  {
    cecon::Mt64& gs = session.seed.stream();
    for (auto& col : u)
      for (auto& x : col) x = gs.runiform();
  }
  std::vector<int64_t> order(static_cast<size_t>(n));
  std::iota(order.begin(), order.end(), int64_t{0});
  std::stable_sort(order.begin(), order.end(), [&](int64_t a, int64_t b) {
    const size_t sa = static_cast<size_t>(a), sb = static_cast<size_t>(b);
    if (group[sa] != group[sb]) return groupLess(group[sa], group[sb]);
    if (inSample[sa] != inSample[sb]) return inSample[sa] > inSample[sb];
    for (const auto& col : u)
      if (col[sa] != col[sb]) return col[sa] < col[sb];
    return false;
  });
  std::vector<char> keep(static_cast<size_t>(n), 1);  // rows outside if/in stay
  int64_t kept = n - nElig;
  {
    std::map<int64_t, int64_t> eligible;
    for (int64_t j = 0; j < n; ++j)
      if (inSample[static_cast<size_t>(j)]) ++eligible[group[static_cast<size_t>(j)]];
    std::map<int64_t, int64_t> taken;
    for (int64_t j : order) {
      const size_t sj = static_cast<size_t>(j);
      if (!inSample[sj]) continue;
      const int64_t g = group[sj];
      const int64_t quota = byCount ? static_cast<int64_t>(amount)
                                    : static_cast<int64_t>(std::floor(
                                          static_cast<double>(eligible[g]) * amount / 100.0 + 0.5));
      const bool take = taken[g] < quota;
      keep[sj] = take ? 1 : 0;
      if (take) {
        ++taken[g];
        ++kept;
      }
    }
  }
  // the kept rows' places in the sorted order
  std::vector<int64_t> rank(static_cast<size_t>(n));
  for (size_t p = 0; p < order.size(); ++p) rank[static_cast<size_t>(order[p])] = static_cast<int64_t>(p);

  const std::string keepVar = "__piet_sample_keep";
  if (ds->has(keepVar))
    return rsError("sample: the scratch column " + keepVar +
                   " already exists in this dataset; rename it and retry.");
  const std::string ordVar = "__piet_sample_order";
  if (ds->has(ordVar))
    return rsError("sample: the scratch column " + ordVar +
                   " already exists in this dataset; rename it and retry.");
  std::vector<std::string> cells, ordCells;
  cells.reserve(static_cast<size_t>(n));
  ordCells.reserve(static_cast<size_t>(n));
  for (int64_t j = 0; j < n; ++j) {
    cells.push_back(keep[static_cast<size_t>(j)] ? "1" : "0");
    ordCells.push_back(std::to_string(rank[static_cast<size_t>(j)]));
  }

  std::string flagged, ordered;
  if (auto err = appendColumn(session, *session.currentHbin(), keepVar, cells, "f64", &flagged))
    return *err;
  if (auto err = appendColumn(session, flagged, ordVar, ordCells, "f64", &ordered)) return *err;
  const std::string out = nextPath(session.workdir(), "sample");
  if (auto err = runVerb({"eval", "--data", ordered, "--keepif", std::string(keepVar) + "==1",
                          "--drop", keepVar, "--out", out}))
    return *err;
  session.load(out);
  // the rows in the order sample's sort left them; that sort's key is gone with
  // the scratch column, so no sort order is claimed after it
  {
    ojson sorted = runSort({ordVar}, session);
    if (sorted.is_object() && sorted.value("type", std::string()) == "error") return sorted;
    ojson dropped = runDrop({ordVar}, session);
    if (dropped.is_object() && dropped.value("type", std::string()) == "error") return dropped;
  }
  if (auto bad = assertRowCount(session, "sample", kept)) return *bad;
  return mutationResult(session, "sample");
}

// ===========================================================================
// splitsample
// ===========================================================================

namespace {

using SsCell = std::pair<double, std::string>;  // a number, or a string's text
using SsKey = std::vector<SsCell>;

SsCell ssCell(Datastore& ds, const std::string& v, int64_t i) {
  if (ds.dtype(v) == "f64") return {ds.col(v).f64()[i], std::string()};
  const int32_t code = ds.col(v).codes()[i];
  const auto& levels = ds.varinfo(v).levels;
  return {0.0, code < 0 || static_cast<size_t>(code) >= levels.size()
                   ? std::string()
                   : levels[static_cast<size_t>(code)]};
}

SsKey ssKey(Datastore& ds, const std::vector<std::string>& vars, int64_t i) {
  SsKey k;
  for (const auto& v : vars) k.push_back(ssCell(ds, v, i));
  return k;
}

// splitsample's two ways of splitting that are not the plain deterministic one:
// balance() (each balance group split on its own) and rround (random rounding:
// units dealt 1..nsplit in turn, the first nsplit of each group's labels then
// permuted at random). The method is splitsample.ado's (StataBE 19.5):
//  - deterministic with balance(): runiform() r1 then r2 over the sample rows in
//    row order (with cluster(): one pair per cluster, in balance-then-cluster
//    order); within a group, in (r1, r2) order, a row (cluster) of rank o starts
//    the next sample once o > round(M[s] * T), M the cumulative shares of split()
//    and T the group's rows (clusters); groups too small for the smallest share
//    get the ado's gap repair; r(n_samples) is the number of values present;
//  - rround: units (rows; with cluster() the clusters, in cluster order) are
//    numbered 1, 2, ..., nsplit, 1, 2, ... within each balance group (a group
//    with fewer than nsplit units padded to nsplit); r1 then r2 over every unit,
//    group by group; the group's first nsplit units, ranked by (r1, r2), give the
//    permutation pi(v) = the number of the unit ranked v; every unit numbered v
//    gets pi(v); split() then joins consecutive subsamples. Ties among rows of
//    one cluster keep their row order (the ado's own order there is the sort's).
std::optional<ojson> splitsampleBalancedOrRounded(
    Datastore& ds, const std::vector<int64_t>& rows, const std::vector<char>& touse,
    const std::optional<std::string>& cluster, const std::vector<std::string>& balance, bool rround,
    long long nsplit, long long nsplitTrue, const std::vector<double>& split,
    const std::vector<double>& values, bool show, cecon::Mt64& g, std::vector<int64_t>* grp,
    std::vector<double>* V, long long* nSamples, std::string* note) {
  (void)touse;
  const size_t nsp = static_cast<size_t>(nsplit);
  // the balance groups (ascending), each holding its rows in row order
  std::map<SsKey, std::vector<int64_t>> groups;
  for (int64_t r : rows) groups[ssKey(ds, balance, r)].push_back(r);
  auto clusterOf = [&](int64_t r) { return ssCell(ds, *cluster, r); };
  std::vector<int64_t>& out = *grp;

  if (!rround) {
    // M and the smallest share m (Nsplit)
    std::vector<double> M(nsp);
    double m = 0;
    if (split.empty()) {
      for (size_t s = 0; s < nsp; ++s) M[s] = static_cast<double>(s + 1);
      m = 1.0 / static_cast<double>(nsplit);
    } else {
      long double run = 0;
      double mn = split[0];
      for (size_t s = 0; s < nsp; ++s) {
        run += split[s];
        M[s] = static_cast<double>(run);
        mn = std::min(mn, split[s]);
      }
      m = mn / M[nsp - 1];
    }
    const double last = M[nsp - 1];
    for (double& x : M) x = x / last;
    // R(s, T) = round(M[s] * T); a sample past nsplit is missing (+inf)
    auto R = [&](int64_t s, double T) {
      if (s < 1 || s > nsplit) return std::numeric_limits<double>::infinity();
      return std::floor(M[static_cast<size_t>(s - 1)] * T + 0.5);
    };
    // the draws, and each group's rows in (r1, r2[, cluster]) order with their rank o
    struct Seq {
      std::vector<int64_t> rowsInOrder;
      std::vector<double> o;
      double T = 0;
    };
    std::vector<Seq> seqs;
    if (!cluster.has_value()) {
      std::vector<double> r1(rows.size()), r2(rows.size());
      for (auto& x : r1) x = g.runiform();
      for (auto& x : r2) x = g.runiform();
      std::unordered_map<int64_t, size_t> pos;
      for (size_t k = 0; k < rows.size(); ++k) pos[rows[k]] = k;
      for (auto& [key, members] : groups) {
        Seq sq;
        sq.rowsInOrder = members;
        std::stable_sort(sq.rowsInOrder.begin(), sq.rowsInOrder.end(), [&](int64_t a, int64_t b) {
          const size_t pa = pos[a], pb = pos[b];
          if (r1[pa] != r1[pb]) return r1[pa] < r1[pb];
          return r2[pa] < r2[pb];
        });
        for (size_t p = 0; p < sq.rowsInOrder.size(); ++p) sq.o.push_back(static_cast<double>(p + 1));
        sq.T = static_cast<double>(members.size());
        seqs.push_back(std::move(sq));
      }
    } else {
      // one draw pair per (group, cluster), in group then cluster order
      std::vector<std::map<SsCell, std::vector<int64_t>>> perGroup;
      for (auto& [key, members] : groups) {
        std::map<SsCell, std::vector<int64_t>> cl;
        for (int64_t r : members) cl[clusterOf(r)].push_back(r);
        perGroup.push_back(std::move(cl));
      }
      std::vector<std::vector<std::pair<double, double>>> draws(perGroup.size());
      for (size_t gi = 0; gi < perGroup.size(); ++gi)
        for (size_t c = 0; c < perGroup[gi].size(); ++c) draws[gi].push_back({g.runiform(), 0.0});
      for (size_t gi = 0; gi < perGroup.size(); ++gi)
        for (auto& d : draws[gi]) d.second = g.runiform();
      for (size_t gi = 0; gi < perGroup.size(); ++gi) {
        std::vector<size_t> ord(perGroup[gi].size());
        std::iota(ord.begin(), ord.end(), size_t{0});
        std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) {
          if (draws[gi][a].first != draws[gi][b].first) return draws[gi][a].first < draws[gi][b].first;
          return draws[gi][a].second < draws[gi][b].second;
        });
        std::vector<const std::vector<int64_t>*> clusters;
        for (const auto& kv : perGroup[gi]) clusters.push_back(&kv.second);
        Seq sq;
        for (size_t rank = 0; rank < ord.size(); ++rank)
          for (int64_t r : *clusters[ord[rank]]) {
            sq.rowsInOrder.push_back(r);
            sq.o.push_back(static_cast<double>(rank + 1));
          }
        sq.T = static_cast<double>(ord.size());
        seqs.push_back(std::move(sq));
      }
    }
    // the recurrence, then the gap repair where a group is too small
    std::vector<std::vector<int64_t>> sv(seqs.size());
    double minT = std::numeric_limits<double>::infinity();
    for (size_t gi = 0; gi < seqs.size(); ++gi) {
      const Seq& sq = seqs[gi];
      minT = std::min(minT, sq.T);
      std::vector<int64_t>& s = sv[gi];
      s.resize(sq.o.size());
      for (size_t p = 0; p < sq.o.size(); ++p) {
        if (p == 0) {
          s[p] = 1;
          continue;
        }
        s[p] = sq.o[p] <= R(s[p - 1], sq.T) ? s[p - 1] : s[p - 1] + 1;
      }
    }
    if (m * minT < 1) {
      const long long imax = nsplit - 1;
      std::vector<std::vector<int64_t>> oldv = sv, newv = sv;
      for (long long i = 1; i <= imax; ++i) {
        bool same = true;
        for (size_t gi = 0; gi < seqs.size(); ++gi)
          for (size_t p = 0; p < seqs[gi].o.size(); ++p) {
            const int64_t o0 = oldv[gi][p];
            const double o = seqs[gi].o[p];
            newv[gi][p] = (o > R(o0, seqs[gi].T) && o <= R(o0 + i, seqs[gi].T)) ? o0 + i : o0;
            if (newv[gi][p] != o0) same = false;
          }
        if (same) break;
        if (i < imax) oldv = newv;
      }
      sv = newv;
      // CheckBalance: a group lacking some sample value is noted
      size_t minDistinct = std::numeric_limits<size_t>::max();
      for (const auto& s : sv) minDistinct = std::min(minDistinct, std::set<int64_t>(s.begin(), s.end()).size());
      if (minDistinct < nsp)
        *note = std::string("note: some groups defined by balance() do not contain every sample ") +
                (show ? "value." : "value; use option show to see which ones.");
    }
    for (size_t gi = 0; gi < seqs.size(); ++gi)
      for (size_t p = 0; p < seqs[gi].rowsInOrder.size(); ++p)
        out[static_cast<size_t>(seqs[gi].rowsInOrder[p])] = sv[gi][p];
    V->clear();
    if (values.empty())
      for (long long s = 1; s <= nsplit; ++s) V->push_back(static_cast<double>(s));
    else
      *V = values;
  } else {
    // units per group: -1 marks a padding unit; a unit is a row (the cluster's
    // representative row with cluster())
    std::vector<std::vector<int64_t>> units;
    std::unordered_map<int64_t, int64_t> repOf;  // row -> the row whose number it takes
    if (balance.empty() && !cluster.has_value()) {
      units.push_back(rows);
    } else if (balance.empty()) {
      std::map<SsCell, std::vector<int64_t>> cl;
      for (int64_t r : rows) cl[clusterOf(r)].push_back(r);
      std::vector<int64_t> u;
      for (const auto& kv : cl) {
        u.push_back(kv.second.front());
        for (int64_t r : kv.second) repOf[r] = kv.second.front();
      }
      units.push_back(u);
    } else {
      for (const auto& [key, members] : groups) {
        std::vector<int64_t> u;
        if (!cluster.has_value()) {
          u = members;
        } else {
          // rows in (cluster, row) order: each cluster's first row, then the
          // first nsplit of the remaining rows
          std::map<SsCell, std::vector<int64_t>> cl;
          for (int64_t r : members) cl[clusterOf(r)].push_back(r);
          std::vector<int64_t> ordered, rest;
          std::set<int64_t> firsts;
          for (const auto& kv : cl) {
            firsts.insert(kv.second.front());
            for (int64_t r : kv.second) {
              ordered.push_back(r);
              repOf[r] = kv.second.front();
              if (r != kv.second.front()) rest.push_back(r);
            }
          }
          std::set<int64_t> extra(rest.begin(),
                                  rest.begin() + static_cast<std::ptrdiff_t>(std::min(rest.size(), nsp)));
          for (int64_t r : ordered)
            if (firsts.count(r) || extra.count(r)) u.push_back(r);
        }
        if (members.size() < nsp)
          for (size_t k = members.size(); k < nsp; ++k) u.push_back(-1);
        units.push_back(u);
      }
    }
    // numbers 1..nsplit in turn, draws over every unit, then each group's permutation
    std::vector<std::vector<double>> r1(units.size()), r2(units.size());
    for (size_t gi = 0; gi < units.size(); ++gi)
      for (size_t k = 0; k < units[gi].size(); ++k) r1[gi].push_back(g.runiform());
    for (size_t gi = 0; gi < units.size(); ++gi)
      for (size_t k = 0; k < units[gi].size(); ++k) r2[gi].push_back(g.runiform());
    std::unordered_map<int64_t, int64_t> unitValue;
    for (size_t gi = 0; gi < units.size(); ++gi) {
      const size_t mfirst = std::min(units[gi].size(), nsp);
      std::vector<size_t> q(mfirst);
      std::iota(q.begin(), q.end(), size_t{0});
      std::stable_sort(q.begin(), q.end(), [&](size_t a, size_t b) {
        if (r1[gi][a] != r1[gi][b]) return r1[gi][a] < r1[gi][b];
        return r2[gi][a] < r2[gi][b];
      });
      for (size_t k = 0; k < units[gi].size(); ++k) {
        const size_t v = k % nsp;  // number v+1
        if (units[gi][k] < 0) continue;
        unitValue[units[gi][k]] = v < mfirst ? static_cast<int64_t>(q[v] % nsp) + 1 : static_cast<int64_t>(v + 1);
      }
    }
    for (int64_t r : rows) {
      auto rep = repOf.find(r);
      out[static_cast<size_t>(r)] = unitValue[rep == repOf.end() ? r : rep->second];
    }
    // split(): consecutive subsamples joined into the requested samples
    if (!split.empty()) {
      std::vector<int64_t> to(nsp + 1, 0);
      int64_t start = 1;
      for (size_t i = 0; i < split.size(); ++i) {
        const int64_t end = start + static_cast<int64_t>(split[i]) - 1;
        for (int64_t s = start; s <= end && s <= nsplit; ++s) to[static_cast<size_t>(s)] = static_cast<int64_t>(i + 1);
        start = end + 1;
      }
      for (int64_t r : rows) out[static_cast<size_t>(r)] = to[static_cast<size_t>(out[static_cast<size_t>(r)])];
    }
    if (!balance.empty()) {
      size_t minDistinct = std::numeric_limits<size_t>::max();
      for (const auto& [key, members] : groups) {
        std::set<int64_t> d;
        for (int64_t r : members) d.insert(out[static_cast<size_t>(r)]);
        minDistinct = std::min(minDistinct, d.size());
      }
      if (minDistinct < static_cast<size_t>(nsplitTrue))
        *note = std::string("note: some groups defined by balance() do not contain every sample ") +
                (show ? "value." : "value; use option show to see which ones.");
    }
    V->clear();
    if (values.empty())
      for (long long s = 1; s <= nsplitTrue; ++s) V->push_back(static_cast<double>(s));
    else
      *V = values;
  }
  if (!balance.empty()) {
    std::set<int64_t> present;
    for (int64_t r : rows) present.insert(out[static_cast<size_t>(r)]);
    *nSamples = static_cast<long long>(present.size());
  } else {
    *nSamples = rround ? nsplitTrue : nsplit;
  }
  return std::nullopt;
}

// show with balance(): one row per balance group, a column of counts (or, with
// percent, percentages) per sample value and a Total, as the ado's list prints it.
std::string splitsampleBalanceTable(const SessionState& session, Datastore& ds,
                                    const std::vector<int64_t>& rows, const std::vector<int64_t>& grp,
                                    const std::vector<double>& V,
                                    const std::vector<std::string>& balance,
                                    const std::optional<std::string>& cluster, const std::string& gen,
                                    bool percent) {
  auto valueOf = [&](int64_t r) { return V[static_cast<size_t>(grp[static_cast<size_t>(r)] - 1)]; };
  std::map<SsKey, std::vector<int64_t>> groups;
  for (int64_t r : rows) groups[ssKey(ds, balance, r)].push_back(r);
  std::set<double> sampleValues;
  for (int64_t r : rows) sampleValues.insert(valueOf(r));
  auto cellText = [&](const std::string& var, int64_t r) -> std::string {
    if (ds.dtype(var) != "f64") return ssCell(ds, var, r).second;
    const double v = ds.col(var).f64()[r];
    auto ln = session.varLblname.find(var);
    if (ln != session.varLblname.end() && v == std::floor(v)) {
      auto defs = session.labelDefs.find(ln->second);
      if (defs != session.labelDefs.end()) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.0f", v);
        auto hit = defs->second.find(buf);
        if (hit != defs->second.end()) return hit->second;
      }
    }
    return piet::fmtStataDefaultG(v);
  };
  const std::string dname = gen.size() > 12 ? gen.substr(0, 12) : gen;
  std::vector<std::string> heads;
  for (const auto& b : balance) heads.push_back(b);
  for (double v : sampleValues) heads.push_back(dname + " " + piet::fmtStataDefaultG(v));
  if (!percent) heads.push_back("Total");
  std::vector<std::vector<std::string>> body;
  std::vector<SsKey> keys;
  for (const auto& [key, members] : groups) {
    std::vector<std::string> line;
    for (const auto& b : balance) line.push_back(cellText(b, members.front()));
    // a cluster counts once per sample value it holds
    std::map<double, std::set<SsCell>> clustersAt;
    std::map<double, double> count;
    for (int64_t r : members) {
      const double v = valueOf(r);
      if (cluster.has_value()) clustersAt[v].insert(ssCell(ds, *cluster, r));
      else count[v] += 1;
    }
    if (cluster.has_value())
      for (const auto& [v, cs] : clustersAt) count[v] = static_cast<double>(cs.size());
    double total = 0;
    for (const auto& kv : count) total += kv.second;
    for (double v : sampleValues) {
      const double c = count.count(v) ? count[v] : 0.0;
      if (percent) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%5.1f", 100.0 * c / total);
        line.push_back(strutil::trim(buf));
      } else {
        line.push_back(piet::fmtStataDefaultG(c));
      }
    }
    if (!percent) line.push_back(piet::fmtStataDefaultG(total));
    body.push_back(line);
    keys.push_back(key);
  }
  std::vector<size_t> w(heads.size());
  for (size_t c = 0; c < heads.size(); ++c) {
    w[c] = heads[c].size();
    for (const auto& line : body) w[c] = std::max(w[c], line[c].size());
  }
  std::vector<bool> left(heads.size(), false);
  for (size_t c = 0; c < balance.size(); ++c) {
    const auto it = session.varMeta.find(balance[c]);
    left[c] = ds.dtype(balance[c]) != "f64" && it != session.varMeta.end() &&
              it->second.format.value_or(std::string()).rfind("%-", 0) == 0;
  }
  auto fmtLine = [&](const std::vector<std::string>& cells) {
    std::string s = "  | ";
    for (size_t c = 0; c < cells.size(); ++c) {
      const std::string pad(w[c] - cells[c].size(), ' ');
      s += left[c] ? cells[c] + pad : pad + cells[c];
      s += c + 1 < cells.size() ? "   " : " |\n";
    }
    return s;
  };
  size_t inner = 2;
  for (size_t c = 0; c < w.size(); ++c) inner += w[c] + (c + 1 < w.size() ? 3 : 0);
  const std::string rule = "  +" + std::string(inner, '-') + "+\n";
  const std::string sep = "  |" + std::string(inner, '-') + "|\n";
  std::string out = rule + fmtLine(heads) + sep;
  for (size_t k = 0; k < body.size(); ++k) {
    // sepby(): a rule where any balance variable but the last changes
    if (k > 0 && balance.size() > 1 &&
        !std::equal(keys[k].begin(), keys[k].end() - 1, keys[k - 1].begin()))
      out += sep;
    out += fmtLine(body[k]);
  }
  out += rule;
  if (cluster.has_value())
    out += percent ? "\nPercentages of clusters shown.\n" : "\nCounts are numbers of clusters.\n";
  return out;
}

}  // namespace

// base/s/splitsample.ado (StataBE 19.5), the deterministic-rounding path with split(),
// values(), cluster(), strok and show/percent (balance() and rround: see
// splitsampleBalancedOrRounded above):
//  - the sample is the observations with no missing value in the varlist (string
//    variables are left out of the varlist unless strok); none is r(2000), and
//    nsplit() above the sample size r(2001);
//  - rseed() is `set seed`; r(rngstate) is c(rngstate) after it;
//  - Split: r1 = runiform() then r2 = runiform() over the sample rows in row
//    order, the rows ranked by (r1, r2); rank p goes to sample s, the cut points
//    being round(s * N / nsplit) (Mata round);
//  - the result is a byte variable at the end of the data, after
//    `cap drop <generate>` -- which, as Stata reads a varlist, also drops the
//    one existing variable the name abbreviates (vs-stata bank: on auto,
//    generate(g) replaces gear_ratio, k stays 12);
//  - r(N), r(n_samples), r(rngstate).
ojson runSplitsample(const eval::ParsedCommand& parsed, SessionState& session) {
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabSplitsample.known,
                                            kVocabSplitsample.unimplemented))
    return ojson(*err);
  if (!session.hasData()) return ojson(eval::noDataLoaded());

  // generate(newvar [, replace]) is required.
  const std::optional<std::string> genOpt = optStrAny(parsed.opts, {"generate", "gen"});
  if (!genOpt.has_value()) return rsErrorRc("option generate() required", 198);
  std::string gen = strutil::trim(*genOpt);
  bool replace = false;
  if (const size_t comma = gen.find(','); comma != std::string::npos) {
    const std::string tail = strutil::trim(gen.substr(comma + 1));
    gen = strutil::trim(gen.substr(0, comma));
    if (lowerOf(tail) == "replace") replace = true;
    else return rsErrorRc("option " + tail + " not allowed", 198);
  }
  if (gen.empty()) return rsErrorRc(replace ? "option replace must be specified after a newvarname"
                                            : "option generate() required",
                                    198);
  // BUG-1120 review: generate() is read as a newvarlist, so a storage type is
  // "byte invalid varname" r(198) and if/in/using/with open a qualifier the option
  // does not take, "if not allowed" r(101) (StataBE 19.5).
  if (auto r = strutil::newVarOptionRefusal(gen)) return rsErrorRc(r->message, r->rc);
  if (!replace) {
    ojson guard = newVarGuard(session, "splitsample", gen);
    if (!guard.is_null()) return guard;
  }
  // nsplit(), split(), values() as splitsample's syntax reads them: split() is a numlist of
  // positive proportions and sets nsplit to its length, values() non-negative ascending
  // integers, one per sample.
  // Both are numlists: blank- or comma-separated numbers and the `a/b`, `a(s)b`
  // ranges, each element the %15.0g text the numlist expander gives (1/3 is 1 2 3).
  auto numlistOf = [&](const std::string& text, std::vector<double>* out) -> std::optional<ojson> {
    std::string spec = text;
    for (char& c : spec)
      if (c == ',') c = ' ';
    std::vector<std::string> elements;
    if (!loops::expandNumlist(spec, &elements)) return rsErrorRc("invalid numlist", 121);
    for (const auto& w : elements) {
      double v = 0;
      if (!parseStrictDouble(w, &v)) return rsErrorRc("invalid numlist", 121);
      out->push_back(v);
    }
    return std::nullopt;
  };
  long long nsplit = 2;
  const std::optional<std::string> nsplitOpt = optStr(parsed.opts, "nsplit");
  if (nsplitOpt.has_value()) {
    if (!parseStrictInt(strutil::trim(*nsplitOpt), &nsplit) || nsplit < 1)
      return rsErrorRc("nsplit() invalid -- invalid numlist", 125);
  }
  std::vector<double> split;
  if (auto sp = optStr(parsed.opts, "split")) {
    if (auto e = numlistOf(*sp, &split)) return *e;
    for (double v : split)
      if (!(v > 0))
        return rsErrorRc("split() invalid -- invalid numlist has elements outside of allowed range", 125);
    // rround counts in whole subsamples: split() must be integers (vs-stata bank
    // 83403e406d88484d `split(.33 .33 .34) rround` r(126)).
    if (hasFlag(parsed.opts, "rround"))
      for (double v : split)
        if (v != std::floor(v))
          return rsErrorRc("split() invalid -- invalid numlist has noninteger elements\n    Option "
                           "rround requires elements of split() numlist to be integers.",
                           126);
    if (nsplitOpt.has_value() && static_cast<long long>(split.size()) != nsplit)
      return rsErrorRc("conflict between option split() and option nsplit()", 198);
    nsplit = static_cast<long long>(split.size());
  }
  std::vector<double> values;
  if (auto vo = optStrAny(parsed.opts, {"values", "value"})) {
    if (auto e = numlistOf(*vo, &values)) return *e;
    for (size_t i = 0; i < values.size(); ++i) {
      if (values[i] < 0)
        return rsErrorRc("values() invalid -- invalid numlist has elements outside of allowed range", 125);
      if (values[i] != std::floor(values[i]))
        return rsErrorRc("values() invalid -- invalid numlist has noninteger elements", 126);
      if (i > 0 && values[i] < values[i - 1])
        return rsErrorRc("values() invalid -- invalid numlist has elements out of order", 124);
    }
    if (static_cast<long long>(values.size()) != nsplit)
      return rsErrorRc("option values() must be a numlist with " + std::to_string(nsplit) + " values", 198);
  }
  const bool show = hasFlag(parsed.opts, "show");
  if (hasFlag(parsed.opts, "percent") && !show)
    return rsErrorRc("percent must be specified with option show", 198);
  const bool strok = hasFlag(parsed.opts, "strok");
  std::optional<std::string> cluster = optStrAny(parsed.opts, {"cluster", "cl", "clu", "clus", "clust", "cluste"});
  if (cluster.has_value()) {
    std::vector<std::string> one = {strutil::trim(*cluster)};
    if (auto err = resolveByKeyNames(session, one)) return *err;
    cluster = one.front();
  }
  // balance(varlist) (bal ... balance): each sample drawn within every balance group.
  std::vector<std::string> balance;
  for (const auto& kv : parsed.opts)
    if (kv.first.size() >= 3 && std::string("balance").compare(0, kv.first.size(), kv.first) == 0 &&
        !kv.second.isBool) {
      std::istringstream in(kv.second.strValue);
      for (std::string w; in >> w;) balance.push_back(w);
    }
  if (!balance.empty())
    if (auto err = resolveByKeyNames(session, balance)) return *err;
  const bool rround = hasFlag(parsed.opts, "rround");
  // rround with split(): split() counts subsamples, nsplit their total.
  const long long nsplitTrue = nsplit;
  if (rround && !split.empty()) {
    double total = 0;
    for (double v : split) total += v;
    nsplit = static_cast<long long>(total);
  }

  Datastore* ds = nullptr;
  try {
    ds = session.datastore();
  } catch (const std::exception& e) {
    return rsError(std::string("splitsample: ") + e.what(), "data_io");
  }
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  const int64_t n = ds->nRows();

  // The sample: marksample over the varlist (string variables leave it unless strok, which
  // marks out their empty strings), then the cluster variable (strings always allowed).
  std::vector<std::string> vl = parsed.varlist;
  if (auto err = resolveByKeyNames(session, vl)) return *err;
  std::vector<char> touse;
  if (auto err = ifInMask(session, parsed, &touse)) return *err;
  ds = session.datastore();
  if (ds == nullptr) return ojson(eval::noDataLoaded());
  auto markout = [&](const std::string& v) {
    if (ds->dtype(v) == "f64") {
      const double* d = ds->col(v).f64();
      for (int64_t i = 0; i < n; ++i)
        if (std::isnan(d[i])) touse[static_cast<size_t>(i)] = 0;
    } else {
      const auto& col = ds->col(v);
      const auto& levels = ds->varinfo(v).levels;
      for (int64_t i = 0; i < n; ++i) {
        const int32_t code = col.codes()[i];
        if (code < 0 || static_cast<size_t>(code) >= levels.size() || levels[static_cast<size_t>(code)].empty())
          touse[static_cast<size_t>(i)] = 0;
      }
    }
  };
  for (const auto& v : vl) {
    if (!ds->has(v)) return rsErrorRc("variable " + v + " not found", 111);
    if (ds->dtype(v) != "f64" && !strok) continue;  // a string variable leaves the varlist
    markout(v);
  }
  if (cluster.has_value()) {
    if (!ds->has(*cluster)) return rsErrorRc("variable " + *cluster + " not found", 111);
    markout(*cluster);
  }
  for (const auto& b : balance) {
    if (!ds->has(b)) return rsErrorRc("variable " + b + " not found", 111);
    markout(b);
  }
  // A cell's sort key (numbers, then strings bytewise), for the balance groups.
  auto cellKey = [&](const std::string& v, int64_t i) -> std::pair<double, std::string> {
    if (ds->dtype(v) == "f64") return {ds->col(v).f64()[i], std::string()};
    const int32_t code = ds->col(v).codes()[i];
    const auto& levels = ds->varinfo(v).levels;
    return {0.0, code < 0 || static_cast<size_t>(code) >= levels.size()
                     ? std::string()
                     : levels[static_cast<size_t>(code)]};
  };
  using BalKey = std::vector<std::pair<double, std::string>>;
  auto balKeyOf = [&](int64_t i) {
    BalKey k;
    for (const auto& b : balance) k.push_back(cellKey(b, i));
    return k;
  };
  // With cluster() and balance(), each cluster must lie in one balance group
  // (assertnested: vs-stata bank 1f407fcd884b6b3e `balance(race) cluster(grade)`
  // r(459) "grade not nested within race").
  if (cluster.has_value() && !balance.empty()) {
    std::map<std::pair<double, std::string>, BalKey> home;
    for (int64_t i = 0; i < n; ++i) {
      if (!touse[static_cast<size_t>(i)]) continue;
      auto it = home.emplace(cellKey(*cluster, i), balKeyOf(i)).first;
      if (it->second != balKeyOf(i)) {
        std::string within;
        for (const auto& b : balance) within += (within.empty() ? "" : " ") + b;
        return rsErrorRc(*cluster + " not nested within " + within, 459);
      }
    }
  }
  int64_t nUse = 0;
  for (char t : touse) nUse += t ? 1 : 0;
  if (nUse == 0) return rsErrorRc("no observations", 2000);
  // the cluster of each sample row: an id in ascending cluster order (numbers by value, text
  // by bytes), as `bysort touse cluster` orders them
  std::vector<int64_t> clusterId(static_cast<size_t>(n), -1);
  int64_t nUnits = nUse;
  if (cluster.has_value()) {
    std::map<double, int64_t> numIds;
    std::map<std::string, int64_t> strIds;
    const bool isNum = ds->dtype(*cluster) == "f64";
    const double* d = isNum ? ds->col(*cluster).f64() : nullptr;
    const auto& levels = ds->varinfo(*cluster).levels;
    for (int64_t i = 0; i < n; ++i) {
      if (!touse[static_cast<size_t>(i)]) continue;
      if (isNum) numIds.emplace(d[i], 0);
      else strIds.emplace(levels[static_cast<size_t>(ds->col(*cluster).codes()[i])], 0);
    }
    int64_t k = 0;
    for (auto& kv : numIds) kv.second = k++;
    for (auto& kv : strIds) kv.second = k++;
    for (int64_t i = 0; i < n; ++i) {
      if (!touse[static_cast<size_t>(i)]) continue;
      clusterId[static_cast<size_t>(i)] =
          isNum ? numIds[d[i]] : strIds[levels[static_cast<size_t>(ds->col(*cluster).codes()[i])]];
    }
    nUnits = k;
  }
  if (nsplit > nUnits) {
    const std::string units = cluster.has_value() ? "clusters" : "observations";
    const std::string tail = std::to_string(nUnits) + ", the number of " + units + ".";
    if (split.empty())
      return rsErrorRc("too many subsamples requested\nnsplit() must be less than or equal to the "
                       "number of " + units + ". nsplit() is " + std::to_string(nsplit) +
                           " and the number of " + units + " is " + std::to_string(nUnits) + ".",
                       2001);
    return rsErrorRc(std::string("too many subsamples requested\n") +
                         (rround ? "Option rround needs to generate n subsamples, where n = " +
                                       std::to_string(nsplit) + " is the sum of the elements of split()."
                                 : "splitsample needs to generate n subsamples, where n = " +
                                       std::to_string(nsplit) + " is the number of elements of split().") +
                         " n must be less than or equal to " + tail,
                     2001);
  }
  // rround with balance(): a balance group with fewer than nsplit observations is
  // padded to nsplit for the draw; more than max(10*_N, 1e5) padding rows is r(2001).
  if (rround && !balance.empty()) {
    std::map<BalKey, int64_t> sizes;
    for (int64_t i = 0; i < n; ++i)
      if (touse[static_cast<size_t>(i)]) ++sizes[balKeyOf(i)];
    double nNew = 0;
    for (const auto& kv : sizes)
      if (nsplit > kv.second) nNew += static_cast<double>(nsplit - kv.second);
    if (nNew > std::max(10.0 * static_cast<double>(n), 1e5)) {
      const std::string units = cluster.has_value() ? "clusters" : "observations";
      return rsErrorRc("insufficient " + units + " in balance() groups for option rround\n" +
                           (split.empty() ? std::string("The number of samples requested")
                                          : "Option rround needs to generate n subsamples, where n = " +
                                                std::to_string(nsplit) +
                                                " is the sum of the elements of split(). The number "
                                                "of subsamples") +
                           " is too large relative to the number of " + units +
                           " in the balance() groups.",
                       2001);
    }
  }

  if (auto rs = optStr(parsed.opts, "rseed")) {
    const ojson set = dispatch("set seed " + strutil::trim(*rs), session);
    if (set.is_array())
      for (const auto& b : set)
        if (b.is_object() && b.value("type", std::string()) == "error") return b;
  }
  const std::string rngstate = session.seed.stream().state_string();

  std::vector<int64_t> rows;
  for (int64_t i = 0; i < n; ++i)
    if (touse[static_cast<size_t>(i)]) rows.push_back(i);
  cecon::Mt64& g = session.seed.stream();
  std::vector<int64_t> grp(static_cast<size_t>(n), 0);  // 1-based sample, before values()
  std::vector<double> V;                                 // sample k -> its value
  std::vector<double> gaps;
  long long nSamples = 0;
  std::string balanceNote;
  if (rround || !balance.empty()) {
    if (auto err = splitsampleBalancedOrRounded(*ds, rows, touse, cluster, balance, rround, nsplit,
                                                nsplitTrue, split, values, show, g, &grp, &V,
                                                &nSamples, &balanceNote))
      return *err;
  } else {
  // Cut points: round(M * units / M[last]) with M the running sum of split() (1..nsplit
  // without it); a sample whose cut equals the one before it is a gap, noted and dropped,
  // and values() (1..nsplit by default) loses the same entries.
  std::vector<double> M;
  {
    double run = 0;
    for (long long s = 1; s <= nsplit; ++s) {
      run += split.empty() ? 1.0 : split[static_cast<size_t>(s - 1)];
      M.push_back(split.empty() ? static_cast<double>(s) : run);
    }
  }
  const double scale = static_cast<double>(nUnits) / M.back();
  std::vector<int64_t> cutAll;
  for (double m : M) cutAll.push_back(static_cast<int64_t>(std::floor(m * scale + 0.5)));
  if (values.empty())
    for (long long s = 1; s <= nsplit; ++s) values.push_back(static_cast<double>(s));
  std::vector<int64_t> cut = {0};
  for (size_t s = 0; s < cutAll.size(); ++s) {
    const int64_t prev = s == 0 ? 0 : cutAll[s - 1];
    if (cutAll.size() > 1 && cutAll[s] - prev == 0) {
      gaps.push_back(values[s]);
      continue;
    }
    cut.push_back(cutAll[s]);
    V.push_back(values[s]);
  }
  nSamples = static_cast<long long>(V.size());

  // Split: two uniforms per unit (row, or cluster in cluster order), units ranked by them.
  const size_t nU = static_cast<size_t>(nUnits);
  std::vector<double> r1(nU), r2(nU);
  for (size_t k = 0; k < nU; ++k) r1[k] = g.runiform();
  for (size_t k = 0; k < nU; ++k) r2[k] = g.runiform();
  std::vector<size_t> ord(nU);
  std::iota(ord.begin(), ord.end(), size_t{0});
  std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) {
    if (r1[a] != r1[b]) return r1[a] < r1[b];
    return r2[a] < r2[b];
  });
  std::vector<int64_t> unitGroup(nU, 0);
  {
    size_t cur = 1;
    for (size_t p = 0; p < ord.size(); ++p) {
      while (cur + 1 < cut.size() && static_cast<int64_t>(p + 1) > cut[cur]) ++cur;
      unitGroup[ord[p]] = static_cast<int64_t>(cur);
    }
  }
  for (size_t k = 0; k < rows.size(); ++k) {
    const size_t unit = cluster.has_value() ? static_cast<size_t>(clusterId[static_cast<size_t>(rows[k])]) : k;
    grp[static_cast<size_t>(rows[k])] = unitGroup[unit];
  }
  }
  // show with balance(): the counts per balance group, read before the data change.
  std::string balanceTable;
  if (show && !balance.empty())
    balanceTable = splitsampleBalanceTable(session, *ds, rows, grp, V, balance, cluster, gen,
                                           hasFlag(parsed.opts, "percent"));
  std::vector<std::string> cells;
  cells.reserve(static_cast<size_t>(n));
  for (int64_t j = 0; j < n; ++j)
    cells.push_back(touse[static_cast<size_t>(j)]
                        ? numCell(V[static_cast<size_t>(grp[static_cast<size_t>(j)] - 1)])
                        : std::string());

  // `cap drop <generate>`: the variable of that name, else the one it abbreviates.
  {
    const std::vector<std::string> names = ds->names();
    std::string target;
    if (std::find(names.begin(), names.end(), gen) != names.end()) {
      target = gen;
    } else {
      std::vector<std::string> hits;
      for (const auto& v : names)
        if (v.size() > gen.size() && v.compare(0, gen.size(), gen) == 0) hits.push_back(v);
      if (hits.size() == 1) target = hits.front();
    }
    if (!target.empty()) {
      ojson dropped = runDrop({target}, session);
      if (dropped.is_object() && dropped.value("type", std::string()) == "error") return dropped;
    }
  }

  std::string out;
  if (auto err = appendColumn(session, *session.currentHbin(), gen, cells, "f64", &out)) return *err;
  session.load(out);
  session.varMeta.erase(gen);
  // `gen byte` then `replace = values()`: the narrowest integer type holding the values
  {
    const double vmax = *std::max_element(V.begin(), V.end());
    const std::string t = vmax <= 100 ? "byte" : vmax <= 32740 ? "int" : "long";
    storage::recordCreateType(session, gen, t, t);
  }

  auto setR = [&]() {
    eval::replaceRClass(session.eval);
    session.eval.rValues.set("N", static_cast<double>(nUse));
    session.eval.rValues.set("n_samples", static_cast<double>(nSamples));
    session.eval.rStrings.set("rngstate", rngstate);
    std::vector<std::string> posted = {"N", "n_samples", "rngstate"};
    if (!balance.empty()) {
      std::string joined;
      for (const auto& b : balance) joined += (joined.empty() ? "" : " ") + b;
      session.eval.rStrings.set("balancevars", joined);
      posted.push_back("balancevars");
    }
    if (cluster.has_value()) {
      session.eval.rValues.set("N_clust", static_cast<double>(nUnits));
      session.eval.rStrings.set("clustvar", *cluster);
      posted.push_back("N_clust");
      posted.push_back("clustvar");
    }
    eval::declareRPosted(session.eval, "splitsample", posted);
  };
  setR();

  ojson blocks = ojson::array();
  for (size_t gI = 0; gI < gaps.size(); ++gI) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.15g", gaps[gI]);
    blocks.push_back(displayBlock(std::string(gI == 0 ? "note: " : "      ") + "sample " + buf +
                                  " has no observations because specified split proportion for "
                                  "that sample is too small."));
  }
  if (!balanceNote.empty()) blocks.push_back(displayBlock(balanceNote));
  blocks.push_back(mutationResult(session, "splitsample", {gen}));
  if (show && !balance.empty()) {
    blocks.push_back(displayBlock(balanceTable));
    setR();
    return blocks;
  }
  if (show) {
    // `tab <generate>`; with cluster(), one observation per cluster and the note under it
    std::string cmdTab = "tabulate " + gen;
    std::string firstVar;
    // The display re-reads cluster(): a cluster variable that `cap drop <generate>` took
    // with it (generate(g) abbreviating grade) is r(111) there, after the split is stored
    // (vs-stata bank bad48a790e7427f9).
    if (cluster.has_value()) {
      Datastore* now = session.datastore();
      if (now == nullptr || !now->has(*cluster)) {
        blocks.push_back(ojson(eval::errorBlock("engine_error",
                                                "variable " + *cluster + " not found\n(error in option cluster())",
                                                std::nullopt, std::nullopt, std::nullopt, "r(111)")));
        return blocks;
      }
    }
    if (cluster.has_value()) {
      firstVar = "__splitsample_first";
      std::vector<std::string> fc(static_cast<size_t>(n), "0");
      std::set<int64_t> seen;
      for (int64_t j = 0; j < n; ++j)
        if (touse[static_cast<size_t>(j)] && seen.insert(clusterId[static_cast<size_t>(j)]).second)
          fc[static_cast<size_t>(j)] = "1";
      std::string out2;
      if (auto err = appendColumn(session, *session.currentHbin(), firstVar, fc, "f64", &out2)) return *err;
      session.load(out2);
      cmdTab += " if " + firstVar;
    }
    ojson tb = dispatch(cmdTab, session);
    for (const auto& b : tb)
      if (b.is_object() && b.value("type", std::string()) != "echo") blocks.push_back(b);
    if (!firstVar.empty()) {
      ojson dropped = runDrop({firstVar}, session);
      if (dropped.is_object() && dropped.value("type", std::string()) == "error") return dropped;
      blocks.push_back(displayBlock("\nTotal is number of clusters."));
    }
    setR();
  }
  return blocks;
}

}  // namespace piet::handlers
