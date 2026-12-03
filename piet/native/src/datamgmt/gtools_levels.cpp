// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Portions derived from centaurean-spookyhash 2015-01-25 (BSD-3-Clause).
// See THIRD_PARTY_NOTICES.
//
// glevelsof's options beyond levelsof's, around an ordinary glevelsof line:
//
//   gen([prefix], [replace])  the distinct levels (over the sample; a level with a missing value
//              only under `missing`) are written in sorted order (under unsorted, in that order,
//              below) into the first J observations of
//              new variables prefix<var> of the source's type, or into the sources themselves
//              under replace; every other observation is missing (vs-stata bank 1aa918ad20052b6a:
//              lv_rep78 int holding 1..5 then 69 missing; 2053b9b18ef717d5 replace).
//   unsorted   the levels in the order of gtools' groups when it skips the sort: sorted when the
//              sample is already sorted by the variables, or when every variable is numeric with
//              whole values, no extended missing value, and a product of ranges gtools can map
//              to the natural numbers (each max - min + 1, one more with a missing value; the
//              product within 2^63 - 1) -- gtools then maps the rows to those numbers in sorted
//              order; otherwise (a string variable, a fractional value, an extended missing, too
//              wide a range, hashmethod(spooky)) ascending in
//              the first 64 bits of the 128-bit SpookyHash (Bob Jenkins' V2, seeds 0 and 0) of
//              the group's by() row laid out as follows, which reproduces gtools' order: each
//              numeric value as its 8 bytes
//              (little-endian IEEE double as Stata holds it: a missing of kind k, 0 for `.` and
//              1..26 for .a...z, is 2^1023 + k * 2^1011), each str# value as its bytes padded
//              with zero bytes to # + 1 (vs-stata bank e65898d467b5ce11: headroom's levels 1.5 3
//              4 3.5 4.5 5 2.5 2). Every missing kind is a level of its own under `missing`. A row
//              of 192 bytes or more (SpookyHash's long form), a strL, or descending -var under
//              unsorted are refused by name.
//   matasave   saves the levels in a Mata object; this build has no Mata object store, so it is
//              refused by name.
#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/session.h"
#include "piet/eval/tokenizer.h"
#include "piet/handlers/gtools_aliases.h"
#include "piet/mutation_result.h"
#include "piet/session_state.h"
#include "piet/storage_type.h"
#include "piet/strutil.h"
#include "column_write_support.h"
#include "data/missing.h"  // cecon::missing_kind, cecon::stata_cmp: the kind of a missing cell

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace column_write_detail;

namespace {

ojson rcErr(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

// SpookyHash V2's short form (messages under 192 bytes; Bob Jenkins' algorithm), derived from
// Guillaume Voirin's C SpookyHash as bundled in stata-gtools (spookyhash_short_mix,
// spookyhash_short_end, spookyhash_short): two seeds and two constants, 32-byte blocks mixed
// in, the length and the tail added, then the end mix; the result is the first two of the four
// state words. Rotation steps are table-driven here; gtools hashes with seeds 0 and 0.
namespace spooky {

constexpr uint64_t kConst = 0xdeadbeefdeadbeefULL;

inline uint64_t rot(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

inline uint64_t le64(const unsigned char* p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}

void shortMix(uint64_t& h0, uint64_t& h1, uint64_t& h2, uint64_t& h3) {
  static const int kRot[12] = {50, 52, 30, 41, 54, 48, 38, 37, 62, 34, 5, 36};
  uint64_t* h[4] = {&h0, &h1, &h2, &h3};
  // Each step rotates one word, adds the next and xors the result into the one before:
  // (h2, h3 -> h0), (h3, h0 -> h1), (h0, h1 -> h2), (h1, h2 -> h3), three times.
  for (int s = 0; s < 12; ++s) {
    const int a = (s + 2) % 4, b = (s + 3) % 4, c = s % 4;
    *h[a] = rot(*h[a], kRot[s]);
    *h[a] += *h[b];
    *h[c] ^= *h[a];
  }
}

void shortEnd(uint64_t& h0, uint64_t& h1, uint64_t& h2, uint64_t& h3) {
  static const int kRot[11] = {15, 52, 26, 51, 28, 9, 47, 54, 32, 25, 63};
  uint64_t* h[4] = {&h0, &h1, &h2, &h3};
  // Each step xors one word into the next, rotates it and adds it back:
  // (h2 -> h3), (h3 -> h0), (h0 -> h1), (h1 -> h2), ...
  for (int s = 0; s < 11; ++s) {
    const int a = (s + 2) % 4, b = (s + 3) % 4;
    *h[b] ^= *h[a];
    *h[a] = rot(*h[a], kRot[s]);
    *h[b] += *h[a];
  }
}

std::pair<uint64_t, uint64_t> short128(const std::vector<unsigned char>& m, uint64_t seed1,
                                       uint64_t seed2) {
  const size_t len = m.size();
  const unsigned char* p = m.data();
  uint64_t a = seed1, b = seed2, c = kConst, d = kConst;
  size_t rem = len % 32;
  if (len > 15) {
    const size_t blocks = (len / 32) * 32;
    for (size_t off = 0; off < blocks; off += 32) {
      c += le64(p + off);
      d += le64(p + off + 8);
      shortMix(a, b, c, d);
      a += le64(p + off + 16);
      b += le64(p + off + 24);
    }
    p += blocks;
    if (rem >= 16) {
      c += le64(p);
      d += le64(p + 8);
      shortMix(a, b, c, d);
      p += 16;
      rem -= 16;
    }
  }
  d += static_cast<uint64_t>(len) << 56;
  if (rem >= 8) {
    c += le64(p);
    for (size_t i = 8; i < rem; ++i) d += static_cast<uint64_t>(p[i]) << (8 * (i - 8));
  } else if (rem > 0) {
    for (size_t i = 0; i < rem; ++i) c += static_cast<uint64_t>(p[i]) << (8 * i);
  } else {
    c += kConst;
    d += kConst;
  }
  shortEnd(a, b, c, d);
  return {a, b};
}

}  // namespace spooky

// Stata's order on the by() variables, every missing kind its own value (. < .a < ... < .z).
int levelCompare(const std::vector<KeyCol>& keys, size_t a, size_t b) {
  for (const auto& k : keys) {
    const int c = k.isString ? keyCompare(k, a, b) : cecon::stata_cmp(k.num[a], k.num[b]);
    if (c != 0) return c;
  }
  return 0;
}

// A numeric value as Stata holds it: a missing of kind k (0 = `.`, 1..26 = .a...z) is the
// double 2^1023 + k * 2^1011.
uint64_t stataBits(double x) {
  uint64_t bits = 0;
  if (std::isnan(x)) {
    const int kind = cecon::missing_kind(x);
    return 0x7FE0000000000000ULL + (static_cast<uint64_t>(kind < 0 ? 0 : kind) << 40);
  }
  std::memcpy(&bits, &x, sizeof(bits));
  return bits;
}

// gtools maps numeric by() rows to the natural numbers (and so keeps them sorted) when no
// value is fractional or an extended missing and the product of the variables' ranges -- each
// max - min + 1, one more when the variable has a missing value -- stays within 2^63 - 1,
// tested one variable at a time as gtools tests it (integer division).
bool gtoolsBijects(const std::vector<KeyCol>& keys, const std::vector<size_t>& rows) {
  constexpr uint64_t kLimit = 9223372036854775807ULL;
  std::vector<uint64_t> ranges;
  for (const auto& k : keys) {
    if (k.isString) return false;
    bool any = false, anyMissing = false;
    double lo = 0, hi = 0;
    for (size_t r : rows) {
      const double z = k.num[r];
      if (std::isnan(z)) {
        if (cecon::missing_kind(z) > 0) return false;
        anyMissing = true;
        continue;
      }
      if (std::ceil(z) != z) return false;
      if (!any) lo = hi = z;
      lo = std::min(lo, z);
      hi = std::max(hi, z);
      any = true;
    }
    const long double range = static_cast<long double>(hi) - lo + 1 + (anyMissing ? 1 : 0);
    if (range > static_cast<long double>(kLimit)) return false;
    ranges.push_back(static_cast<uint64_t>(range));
  }
  uint64_t worst = ranges.empty() ? 1 : ranges[0], range = 1;
  for (size_t k = 0; k + 1 < ranges.size(); ++k) {
    if (worst > kLimit / range) return false;
    worst *= range;
    range = ranges[k + 1];
  }
  return worst <= kLimit / range;
}

// The groups of `rows` (sample rows in data order), each as its first row, in gtools' unsorted
// order (see the file header); `levels` is the same groups in sorted order.
std::optional<ojson> unsortedOrder(SessionState& session, const std::vector<std::string>& vars,
                                   const std::vector<KeyCol>& keys, const std::vector<size_t>& rows,
                                   const std::vector<size_t>& levels, bool forceHash,
                                   std::vector<size_t>* out) {
  *out = levels;
  bool sortedAlready = true;
  for (size_t i = 1; i < rows.size() && sortedAlready; ++i)
    sortedAlready = levelCompare(keys, rows[i - 1], rows[i]) <= 0;
  if (!forceHash && sortedAlready) return std::nullopt;
  if (!forceHash && gtoolsBijects(keys, rows)) return std::nullopt;
  // The row layout: 8 bytes a number, # + 1 a str#.
  std::vector<size_t> widths;
  for (size_t j = 0; j < vars.size(); ++j) {
    if (!keys[j].isString) {
      widths.push_back(8);
      continue;
    }
    auto it = session.varMeta.find(vars[j]);
    std::string t = it != session.varMeta.end() && it->second.stataType.has_value()
                        ? *it->second.stataType
                        : std::string();
    if (t.rfind("str", 0) != 0 || t == "strL" || t.size() < 4)
      return ojson(eval::unsupportedCommand("glevelsof, unsorted with a strL or untyped string",
                                            std::nullopt, std::nullopt,
                                            "refused:glevelsof_unsorted_strl",
                                            eval::UnsupportedCommandKind::kNotImplemented));
    widths.push_back(static_cast<size_t>(std::stoi(t.substr(3))) + 1);
  }
  size_t rowbytes = 0;
  for (size_t w : widths) rowbytes += w;
  if (rowbytes >= 192)
    return ojson(eval::unsupportedCommand("glevelsof, unsorted with by() rows of 192 bytes or more",
                                          std::nullopt, std::nullopt,
                                          "refused:glevelsof_unsorted_wide",
                                          eval::UnsupportedCommandKind::kNotImplemented));
  std::vector<std::pair<uint64_t, size_t>> hashed;
  for (size_t r : levels) {
    std::vector<unsigned char> m;
    for (size_t j = 0; j < vars.size(); ++j) {
      if (keys[j].isString) {
        std::string s = keys[j].str[r];
        if (s.size() > widths[j] - 1) s.resize(widths[j] - 1);
        for (char ch : s) m.push_back(static_cast<unsigned char>(ch));
        for (size_t z = s.size(); z < widths[j]; ++z) m.push_back(0);
      } else {
        const uint64_t bits = stataBits(keys[j].num[r]);
        for (int b = 0; b < 8; ++b) m.push_back(static_cast<unsigned char>(bits >> (8 * b)));
      }
    }
    hashed.emplace_back(spooky::short128(m, 0, 0).first, r);
  }
  std::stable_sort(hashed.begin(), hashed.end(),
                   [](const auto& a, const auto& b) { return a.first < b.first; });
  out->clear();
  for (const auto& h : hashed) out->push_back(h.second);
  return std::nullopt;
}

}  // namespace

bool glevelsofNeedsExtras(const eval::ParsedCommand& parsed) {
  for (const auto& kv : parsed.opts)
    if (kv.first == "gen" || kv.first == "unsorted" || kv.first == "matasave") return true;
  return false;
}

ojson runGlevelsofExtras(const eval::ParsedCommand& parsed, SessionState& session) {
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  std::optional<std::string> gen;
  bool missing = false, unsorted = false, forceHash = false, clean = false;
  std::optional<std::string> localName;
  std::string rest;
  for (const auto& kv : parsed.opts) {
    const std::string& k = kv.first;
    if (k == "matasave")
      return ojson(eval::unsupportedCommand("glevelsof, matasave", std::nullopt, std::nullopt,
                                            "refused:glevelsof_matasave",
                                            eval::UnsupportedCommandKind::kNotImplemented));
    if (k == "gen") {
      gen = kv.second.isBool ? std::string() : kv.second.strValue;
      continue;
    }
    if (k == "unsorted") {
      unsorted = true;
      continue;
    }
    if (k == "missing") missing = true;
    if (k == "clean") clean = true;
    if (k == "local" && !kv.second.isBool) localName = strutil::trim(kv.second.strValue);
    if (k == "hashmethod" && !kv.second.isBool) {
      const std::string h = strutil::lower(strutil::trim(kv.second.strValue));
      forceHash = h == "spooky" || h == "2";
    }
    rest += " " + k + (kv.second.isBool ? "" : "(" + kv.second.strValue + ")");
  }
  if (unsorted)
    for (const auto& w : parsed.varlist)
      if (!w.empty() && w[0] == '-')
        return ojson(eval::unsupportedCommand("glevelsof -varname, unsorted", std::nullopt,
                                              std::nullopt, "refused:glevelsof_unsorted_desc",
                                              eval::UnsupportedCommandKind::kNotImplemented));
  std::string prefix;
  bool replace = false;
  if (gen.has_value()) {
    const size_t comma = gen->find(',');
    prefix = strutil::trim(gen->substr(0, comma));
    if (comma != std::string::npos) {
      const std::string tail = strutil::trim(gen->substr(comma + 1));
      if (!tail.empty() && tail != "replace") return rcErr("option gen() incorrectly specified", 198);
      replace = tail == "replace";
    }
    if (prefix.empty() == !replace)
      return rcErr("gen(): give a prefix or replace, not both", 198);
  }
  std::vector<std::string> vars;
  if (auto e = resolveVars(session, parsed.varlist, &vars)) return *e;
  if (vars.empty()) return rcErr("varlist required", 100);
  if (gen.has_value() && !replace)
    for (const auto& v : vars)
      if (columnExists(session, prefix + v)) return rcErr("variable " + prefix + v + " already defined", 110);
  // The levels line itself: the display and r() are levelsof's for glevelsof.
  std::string line = "glevelsof";
  for (const auto& v : vars) line += " " + v;
  if (parsed.ifExpr.has_value() && !parsed.ifExpr->empty()) line += " if " + *parsed.ifExpr;
  if (parsed.inRange.has_value() && !parsed.inRange->empty()) line += " in " + *parsed.inRange;
  if (!rest.empty()) line += "," + rest;
  ojson shown = dispatch(line, session);
  if (auto e = firstError(shown)) return *e;
  ojson out = ojson::array();
  if (shown.is_array()) {
    for (const auto& b : shown)
      if (b.is_object() && b.value("type", std::string()) != "echo") out.push_back(b);
  } else {
    out.push_back(shown);
  }
  if (!gen.has_value() && !unsorted) return out;
  // The nested lines below (the sample's mark, generate/replace) clear r(); what glevelsof left
  // is put back.
  const eval::OrderedFloatDict rKeep = session.eval.rValues;
  const auto rStringsKeep = session.eval.rStrings;
  const auto declaredCmd = session.eval.rDeclaredCmd;
  const auto declaredNames = session.eval.rDeclaredNames;
  std::optional<std::string> reordered;  // r(levels) in the unsorted order
  auto putBack = [&]() {
    session.eval.rValues = rKeep;
    session.eval.rStrings = rStringsKeep;
    if (reordered.has_value() && rStringsKeep.contains("levels")) {
      // A write now marks r() as this command's: every result is written again, so none of
      // glevelsof's is taken for a stale one from before the command.
      for (const auto& item : rKeep.items()) session.eval.rValues.set(item.first, item.second);
      for (const auto& item : rStringsKeep.items()) session.eval.rStrings.set(item.first, item.second);
      session.eval.rStrings.set("levels", *reordered);
    }
    session.eval.rDeclaredCmd = declaredCmd;
    session.eval.rDeclaredNames = declaredNames;
  };
  // The distinct levels over the sample, sorted (each as its first row).
  std::vector<char> mask;
  if (auto e = sampleMask(session, parsed, &mask)) return *e;
  Datastore* ds = session.datastore();
  std::vector<KeyCol> keys;
  for (const auto& v : vars) keys.push_back(readKeyCol(*ds, v));
  std::vector<size_t> dataRows;
  for (size_t r = 0; r < mask.size(); ++r) {
    if (!mask[r]) continue;
    bool miss = false;
    for (const auto& k : keys) miss = miss || keyMissing(k, r);
    if (miss && !missing) continue;
    dataRows.push_back(r);
  }
  std::vector<size_t> rows = dataRows;
  std::stable_sort(rows.begin(), rows.end(),
                   [&](size_t a, size_t b) { return levelCompare(keys, a, b) < 0; });
  std::vector<size_t> levels;
  for (size_t i = 0; i < rows.size(); ++i)
    if (i == 0 || levelCompare(keys, rows[i - 1], rows[i]) != 0) levels.push_back(rows[i]);
  if (unsorted) {
    std::vector<size_t> order;
    if (auto e = unsortedOrder(session, vars, keys, dataRows, levels, forceHash, &order)) return *e;
    // Put the levels in that order everywhere glevelsof wrote them: the block, r(levels) and
    // local(). The block lists them in sorted order, one entry a level; when its count is not
    // the count of levels here, the reordering cannot be made and the line is refused.
    ojson* block = nullptr;
    for (auto& b : out)
      if (b.is_object() && b.value("type", std::string()) == "levelsof") block = &b;
    if (order != levels &&
        (block == nullptr || !block->contains("levels") || !(*block)["levels"].is_array() ||
         (*block)["levels"].size() != levels.size()))
      return ojson(eval::unsupportedCommand(
          "glevelsof, unsorted where the listed levels are not the groups (" +
              std::to_string(levels.size()) + " groups)",
          std::nullopt, std::nullopt, "refused:glevelsof_unsorted_count",
          eval::UnsupportedCommandKind::kNotImplemented));
    if (order != levels) {
      std::vector<size_t> pos(order.size());
      for (size_t i = 0; i < order.size(); ++i)
        pos[i] = static_cast<size_t>(std::find(levels.begin(), levels.end(), order[i]) - levels.begin());
      const ojson sortedLevels = (*block)["levels"];
      ojson newLevels = ojson::array();
      for (size_t p : pos) newLevels.push_back(sortedLevels[p]);
      const bool oneNumeric = vars.size() == 1 && !keys[0].isString;
      const bool oneString = vars.size() == 1 && keys[0].isString;
      const std::string sep = rStringsKeep.contains("sep") ? rStringsKeep.get("sep") : std::string(" ");
      std::string joined;
      for (size_t i = 0; i < newLevels.size(); ++i) {
        std::string cell = newLevels[i].get<std::string>();
        if (oneString && !clean) cell = "`\"" + cell + "\"'";
        joined += (i ? sep : std::string()) + cell;
      }
      if (oneNumeric) {
        // glevelsof writes a leading-zero fraction after a blank as ".5" (see levels_command).
        for (const auto& [from, to] : {std::pair<std::string, std::string>{" 0.", " ."},
                                       std::pair<std::string, std::string>{"-0.", "-."}})
          for (size_t p = joined.find(from); p != std::string::npos; p = joined.find(from, p + to.size()))
            joined.replace(p, from.size(), to);
      }
      (*block)["levels"] = newLevels;
      if (!block->value("silent", false)) (*block)["text"] = joined;
      reordered = joined;
      if (localName.has_value() && !localName->empty()) session.eval.locals.set(*localName, joined);
    }
    levels = order;
  }
  if (!gen.has_value()) {
    putBack();
    return out;
  }
  const size_t n = mask.size();
  std::vector<std::string> made;
  for (size_t j = 0; j < vars.size(); ++j) {
    const KeyCol& k = keys[j];
    std::vector<std::string> cells(n);
    for (size_t i = 0; i < levels.size() && i < n; ++i)
      cells[i] = k.isString ? k.str[levels[i]] : numCell(k.num[levels[i]]);
    const std::string tmp = "__piet_glv_tmp";
    dropColumns(session, {tmp});
    if (auto e = setColumn(session, tmp, cells, k.isString, true, k.isString ? "" : "double"))
      return *e;
    const std::string type = storage::resolveReplaceType(session, vars[j]);
    const std::string target = replace ? vars[j] : prefix + vars[j];
    std::vector<std::string> lines;
    if (replace) lines.push_back("quietly replace " + target + " = " + tmp);
    else lines.push_back("quietly generate " + type + " " + target + " = " + tmp);
    lines.push_back("quietly drop " + tmp);
    for (const auto& l : lines) {
      ojson r = dispatch(l, session);
      if (auto e = firstError(r)) {
        dropColumns(session, {tmp});
        return *e;
      }
    }
    made.push_back(target);
  }
  putBack();
  out.push_back(mutationResult(session, replace ? "replace" : "gen", replace ? std::vector<std::string>() : made));
  return out;
}

}  // namespace piet::handlers
