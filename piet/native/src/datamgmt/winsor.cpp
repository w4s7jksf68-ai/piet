// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// winsor -- Nicholas J. Cox's winsor.ado (AER-SCOPE1 bundle A, 2026-09-03).
//
//     winsor VAR, gen(NEWVAR) p(#) | h(#) [highonly] [lowonly]
//
// WHY THIS IS A SEPARATE HANDLER AND NOT A ROUTE INTO runWinsor2 (winsor2.cpp).
// The two commands agree on intent and disagree on the number. winsor2 clamps at
// the `_pctile` value, which AVERAGES the two neighbouring observations when N*p
// lands on an integer; winsor.ado replaces the h lowest observations with the
// (h+1)-th ORDER STATISTIC -- an actually observed value, never an interpolation.
// The disagreement is invisible downstream (both produce a plausible winsorized
// column of the right shape), so aliasing one to the other would be a silent
// wrong answer rather than a missing feature. Hence: order statistics only below,
// and no call into the winsor2 machinery.
//
// OPEN QUESTION, deliberately recorded rather than guessed at. Cox derives the
// tail count from p() as floor(p*N) here; the alternative reading of winsor.ado
// is a ROUNDED count, round(p*N). The two differ for exactly the samples where
// p*N is not already an integer, which is most of them, so this is a real fork
// and not a rounding nicety. Resolving it needs `viewsource winsor.ado` in real
// Stata; the answer changes exactly one expression -- the `hFromP` line below --
// and nothing else in this file.
//
// The SAME source check settles a second fork on that same line, so record it
// here rather than let a reader think `hFromP` has only one unknown in it: the
// count multiplied by p() is the NON-MISSING count (the plan's decision, and
// what `n` below is), not _N. The two coincide on a column with no missing
// values -- which is every fixture this bundle freezes -- so no gate in the
// tree can tell them apart today.
#include "piet/handlers/data_values.h"
#include "dataset_shape_support.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "io/win_compat.h"  // cecon::to_native_path, cecon::native_exists
#include "piet/cobra_runner.h"
#include "piet/column_fetch.h"
#include "piet/datastore.h"
#include "piet/eval/errors.h"
#include "piet/eval/session.h"
#include "piet/mutation_result.h"
#include "piet/scratch_seq.h"
#include "piet/session_state.h"

namespace piet::handlers {

using ojson = nlohmann::ordered_json;

namespace {

// BUG-233: the vocabulary is registered so the dispatcher canonicalizes an
// accepted abbreviation BEFORE this handler's own `k == "gen"` comparisons run.
// Without the registration a legal `winsor x, gene(y) p(.01)` passes the reject
// net (a unique >=2-char prefix) and is then dropped unread by the key
// comparisons below -- accepted, ignored, no diagnostic. `g`/`gen`/`generate`
// are all listed because winsor.ado accepts all three spellings, and the net's
// `known` set must enumerate real aliases rather than assume prefix resolution
// will cover them (a 1-char key like `g` is never prefix-resolved).
const eval::OptVocab& kWinsorCoxVocab = eval::registerOptVocab(
    {"winsor"}, {{"g", "gen", "generate", "p", "h", "highonly", "lowonly"}, {}});

ojson wcError(const std::string& message, const std::string& code = "engine_error") {
  return ojson(eval::engineError(message, code));
}

ojson wcErrorRc(const std::string& message, int rc) {
  return ojson(eval::errorBlock("syntax_error", message, std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

// Shortest round-tripping decimal, for echoing the user's own p()/h() back in a
// rejection message without inventing digits they did not type.
std::string fmtNum(double v) {
  char buf[64];
  for (int prec = 1; prec <= 17; ++prec) {
    std::snprintf(buf, sizeof(buf), "%.*g", prec, v);
    if (std::strtod(buf, nullptr) == v) return std::string(buf);
  }
  std::snprintf(buf, sizeof(buf), "%.17g", v);
  return std::string(buf);
}

// Whole-string numeric parse: a trailing-garbage value such as p(0.01x) must be
// REJECTED, not silently truncated to 0.01 (std::stod's own behavior), because a
// truncated tail fraction is a different winsorization with no diagnostic.
bool parseDouble(const std::string& s, double* out) {
  if (s.empty()) return false;
  const char* begin = s.c_str();
  char* end = nullptr;
  const double v = std::strtod(begin, &end);
  if (end == begin) return false;
  while (*end == ' ' || *end == '\t') ++end;
  if (*end != '\0') return false;
  if (!std::isfinite(v)) return false;
  *out = v;
  return true;
}

// mintScratchPath always names a ".hbin"; the setcol payload is a CSV. Registering
// the minted .hbin name and then writing a .csv beside it would leave the file
// that actually exists unregistered, which is exactly the BUG-389 orphan class the
// mint registry exists to close (sweepOrphanScratch only removes paths it knows).
// So: take the helper's uniqueness, hand back the registration for the name that
// is never created, and register the name that is.
std::string mintCsvPath(const std::string& workdir, const std::string& prefix) {
  const std::string hbin = mintScratchPath(workdir, prefix);
  forgetScratchMint(hbin);
  const std::string csv = hbin.substr(0, hbin.size() - 5) + ".csv";  // 5 == strlen(".hbin")
  registerScratchMint(csv);
  return csv;
}

// The headerless single-column payload `cobra setcol` reads (Frame::read_csv_column
// -- one raw value per row, row count == n_rows). An EMPTY line is how a missing
// value is spelled in that format; writing "nan" or "." instead would land a
// literal token in a numeric column.
bool writeValuesCsv(const std::string& path, const std::vector<double>& vals) {
  std::ofstream f(cecon::to_native_path(path));
  if (!f) return false;
  f.setf(std::ios::fmtflags(0), std::ios::floatfield);
  f.precision(17);
  for (double v : vals) {
    if (!std::isnan(v)) f << v;
    f << "\n";
  }
  return static_cast<bool>(f);
}

// cobra reports a structured failure as {"error":{"code","message"}} on stderr.
// Surfacing the raw stderr blob instead would put JSON punctuation in front of the
// user; surfacing nothing would make a failed setcol indistinguishable from a
// successful one at the call site.
std::string cobraFailure(const CobraRunResult& r) {
  std::string text = r.stderr_text;
  if (!text.empty()) {
    try {
      const nlohmann::json parsed = nlohmann::json::parse(text);
      if (parsed.is_object() && parsed.contains("error") && parsed["error"].is_object() &&
          parsed["error"].contains("message")) {
        text = parsed["error"]["message"].get<std::string>();
      }
    } catch (const std::exception&) {
      // Not structured: the raw text below is the best available account.
    }
  }
  if (text.empty()) text = r.error;
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  if (text.empty()) text = "cobra setcol failed with exit code " + std::to_string(r.exit_code);
  return text;
}

}  // namespace

ojson runWinsorCox(const eval::ParsedCommand& parsed, SessionState& session) {
  // The reject net runs FIRST, before any column is read or any scratch file is
  // minted: a command that is going to be refused must cost nothing.
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kWinsorCoxVocab.known,
                                            kWinsorCoxVocab.unimplemented)) {
    return ojson(*err);
  }

  if (parsed.varlist.empty()) return wcError("winsor: no variable specified");
  if (parsed.varlist.size() > 1) {
    // winsor.ado's syntax is `varname`, singular. Winsorizing only the first of a
    // list and dropping the rest would be a silent partial answer.
    // r(103) "too many variables specified" (vs-stata bank `winsor price mpg,
    // gen(pw) p(0.1)`).
    return wcErrorRc("too many variables specified", 103);
  }
  const std::string varname = parsed.varlist[0];

  std::string genName;
  bool haveP = false;
  bool haveH = false;
  double pOpt = 0.0;
  double hOpt = 0.0;
  bool highOnly = false;
  bool lowOnly = false;

  for (const auto& kv : parsed.opts) {
    const std::string& k = kv.first;
    const eval::OptValue& v = kv.second;
    if (k == "g" || k == "gen" || k == "generate") {
      if (v.isBool || v.strValue.empty()) {
        return wcError("winsor: option gen() requires a new variable name");
      }
      genName = v.strValue;
    } else if (k == "p") {
      if (v.isBool || !parseDouble(v.strValue, &pOpt)) {
        return wcError("winsor: option p() requires a number");
      }
      haveP = true;
    } else if (k == "h") {
      if (v.isBool || !parseDouble(v.strValue, &hOpt)) {
        return wcError("winsor: option h() requires a number");
      }
      haveH = true;
    } else if (k == "highonly") {
      highOnly = true;
    } else if (k == "lowonly") {
      lowOnly = true;
    }
  }

  // winsor.ado has no `replace` mode at all, so gen() is not merely the usual
  // way to name the output -- it is the only one.
  if (genName.empty()) return wcError("winsor: option gen() required");
  if (haveP && haveH) {
    return wcErrorRc("use either h() option or p() option", 198);  // vs-stata bank: r(198)
  }
  if (!haveP && !haveH) {
    return wcErrorRc("h() or p() option required, h( ) or p() > 0", 198);  // vs-stata bank: r(198)
  }
  // highonly with lowonly: each one switches off the other tail, so nothing is
  // clamped and the new variable is a copy (winsor.ado takes the pair without
  // complaint; its label says "low only").
  if ((haveP && pOpt < 0.0) || (haveH && hOpt < 0.0)) return wcErrorRc("invalid negative value", 198);
  if (haveP && pOpt >= 0.5) return wcErrorRc("p() too high", 198);
  if (haveH && (hOpt != std::floor(hOpt))) {
    return wcError("winsor: h(" + fmtNum(hOpt) + ") is not an integer value");
  }

  if (!session.currentHbin().has_value()) return eval::noDataLoaded();

  // The if/in sample, evaluated before any column is read (the evaluation reloads
  // the head, which would leave a datastore pointer taken earlier dangling).
  std::vector<char> inSample;
  if (auto e = dataset_shape_detail::ifInMask(session, parsed, &inSample)) return *e;

  // Reading ONE column (plus, when it exists, the gen() target) instead of
  // materializing the head. `genName` rides in as an EXPRESSION rather than via
  // alsoInclude on purpose: referencedColumns only reports identifiers the shadow
  // card CONFIRMS, so "the projection came back carrying genName" is precisely the
  // statement "that variable already exists" -- which is the check this handler
  // owes before it writes. alsoInclude would have been added unconditionally and
  // told us nothing. When the card cannot be trusted the projection is nullopt and
  // both questions fall back to the real datastore below, where they are direct.
  const std::string* genExpr = &genName;
  std::string miniPath;
  std::unique_ptr<Datastore> mini;
  if (auto cols = referencedColumns(session, {genExpr}, varname)) {
    mini = fetchColumns(session, *cols, session.workdir(), &miniPath);
  }
  if (mini && !mini->has(varname)) mini.reset();  // subject absent -> not usable
  Datastore* ds = mini ? mini.get() : session.datastore();
  if (ds == nullptr) return eval::noDataLoaded();

  if (!ds->has(varname)) {
    // "variable ... not found" is the wording eval::coarseRc maps to Stata's
    // r(111); rephrasing it would silently downgrade the rc to the generic 1.
    return wcError("winsor: variable " + varname + " not found");
  }
  if (ds->has(genName)) {
    // "already defined" is the wording coarseRc maps to r(110) (confirm new
    // variable). Same reason as above: the phrase is load-bearing.
    return wcError("winsor: variable " + genName + " already defined");
  }
  if (ds->dtype(varname) != "f64") {
    // winsor.ado "works with strings" (its own header; marksample, strok): the
    // sample is the if/in rows whose string is not empty, sorted bytewise, and
    // the h smallest / largest become the (h+1)-th smallest / largest string
    // (vs-stata bank c3d0262b3a38a0a2 `winsor make, gen(pw) p(0.1)` rc 0, r(N) 74).
    const std::vector<std::string> text = dataset_shape_detail::columnAsStrings(*ds, varname);
    std::vector<std::string> sortedS;
    for (size_t i = 0; i < text.size(); ++i)
      if (!text[i].empty() && inSample[i]) sortedS.push_back(text[i]);
    eval::replaceRClass(session.eval);
    session.eval.rValues.set("N", static_cast<double>(sortedS.size()));
    eval::declareRPosted(session.eval, "winsor", {"N"});
    if (sortedS.empty()) return wcErrorRc("no observations", 2000);
    std::sort(sortedS.begin(), sortedS.end());
    const int64_t ns = static_cast<int64_t>(sortedS.size());
    if (haveH && !(hOpt >= 0.0 && hOpt <= static_cast<double>(ns)))
      return wcError("winsor: h(" + fmtNum(hOpt) + ") is out of range for N = " +
                     std::to_string(ns) + " non-missing observations");
    const int64_t hs = haveH ? static_cast<int64_t>(hOpt)
                             : static_cast<int64_t>(std::floor(pOpt * static_cast<double>(ns)));
    if (hs <= 0) return wcErrorRc("0 values to be Winsorized", 198);
    if (hs * 2 >= ns)
      return wcErrorRc(std::to_string(hs) + " values to be Winsorized, " + std::to_string(ns) +
                           " in data",
                       198);
    const std::string& loS = sortedS[static_cast<size_t>(hs)];
    const std::string& hiS = sortedS[static_cast<size_t>(ns - hs - 1)];
    const std::string csvPathS = mintCsvPath(session.workdir(), "winsor_cox_str");
    {
      std::ofstream csv(cecon::to_native_path(csvPathS), std::ios::binary);
      if (!csv) return wcError("winsor: could not write the winsorized values");
      for (size_t i = 0; i < text.size(); ++i) {
        std::string v;
        if (!text[i].empty() && inSample[i]) {
          v = text[i];
          if (!highOnly && v < loS) v = loS;
          if (!lowOnly && v > hiS) v = hiS;
        }
        std::string esc = "\"";
        for (char c : v) esc += c == '"' ? std::string("\"\"") : std::string(1, c);
        csv << esc << "\"\n";
      }
      csv.flush();
      if (!csv) return wcError("winsor: could not write the winsorized values");
    }
    const std::string outPathS = mintScratchPath(session.workdir(), "winsor_cox");
    const CobraRunResult rs =
        runCobra({"setcol", "--data", *session.currentHbin(), "--var", genName, "--values",
                  csvPathS, "--dtype", "factor", "--new", "--out", outPathS});
    if (!rs.ok) return wcError("winsor: " + cobraFailure(rs));
    if (!cecon::native_exists(outPathS))
      return wcError("winsor: failed writing output dataset (disk full or I/O error)");
    // the new variable is the source's type (`gen `type' generate = varlist`)
    const auto srcMeta = session.varMeta.find(varname);
    std::optional<std::string> srcType;
    if (srcMeta != session.varMeta.end()) srcType = srcMeta->second.stataType;
    session.load(outPathS);
    if (srcType.has_value()) session.varMeta[genName].stataType = srcType;
    std::string pText;
    {
      char b[64];
      std::snprintf(b, sizeof(b), "%.15g", pOpt);
      pText = b;
      if (pText.rfind("0.", 0) == 0) pText.erase(0, 1);
    }
    session.varMeta[genName].label =
        varname + ", " + (haveP ? "Winsorized fraction " + pText
                                : "Winsorized extreme " + std::to_string(hs)) +
        (lowOnly ? ", low only" : highOnly ? ", high only" : "");
    eval::replaceRClass(session.eval);
    session.eval.rValues.set("N", static_cast<double>(ns));
    eval::declareRPosted(session.eval, "winsor", {"N"});
    return mutationResult(session, "gen", {genName});
  }

  const cecon::Column& column = ds->col(varname);
  const double* data = column.f64();
  const int64_t count = column.nbytes / static_cast<int64_t>(sizeof(double));
  if (data == nullptr || count != ds->nRows()) {
    // setcol's payload contract is row-count == n_rows; a short payload would be
    // accepted as a differently-shaped column rather than refused.
    return wcError("winsor: could not read " + varname + " as a full-length numeric column");
  }

  // marksample: the sample is the if/in rows where the variable is not missing.
  std::vector<double> sorted;
  sorted.reserve(static_cast<size_t>(count));
  for (int64_t i = 0; i < count; ++i) {
    if (!std::isnan(data[i]) && inSample[static_cast<size_t>(i)]) sorted.push_back(data[i]);
  }
  if (sorted.empty()) {
    eval::replaceRClass(session.eval);  // `qui count if touse` ran: r(N) = 0
    session.eval.rValues.set("N", 0.0);
    eval::declareRPosted(session.eval, "winsor", {"N"});
    return wcErrorRc("no observations", 2000);
  }
  std::sort(sorted.begin(), sorted.end());
  const int64_t n = static_cast<int64_t>(sorted.size());

  // Range-check h() BEFORE the narrowing cast: converting an out-of-range double
  // to int64_t is undefined behavior, so a typo like h(1e30) must be refused here
  // rather than by the h*2 >= n test below, which would never see an honest value.
  if (haveH && !(hOpt >= 0.0 && hOpt <= static_cast<double>(n))) {
    return wcError("winsor: h(" + fmtNum(hOpt) + ") is out of range for N = " +
                   std::to_string(n) + " non-missing observations");
  }

  // THE fork recorded at the top of this file: floor, not round.
  const int64_t hFromP = static_cast<int64_t>(std::floor(pOpt * static_cast<double>(n)));
  const int64_t h = haveH ? static_cast<int64_t>(hOpt) : hFromP;
  if (h <= 0) {
    // h() and p() both zero was refused above; a p() whose share of the sample
    // rounds down to no observation is the ado's "0 values to be Winsorized".
    return wcErrorRc("0 values to be Winsorized", 198);
  }
  if (h * 2 >= n) {
    // The two tails must not meet: at h == n/2 every observation is a tail
    // observation and lo would exceed hi, i.e. an empty clamp interval.
    // StataBE: r(198) "50 values to be Winsorized, 74 in data" (vs-stata bank
    // `winsor price, gen(pw) h(50)`).
    return wcErrorRc(std::to_string(h) + " values to be Winsorized, " + std::to_string(n) +
                         " in data",
                     198);
  }

  // ORDER STATISTICS: the (h+1)-th smallest and the (h+1)-th largest OBSERVED
  // values. No interpolation and no averaging of neighbours -- that averaging is
  // winsor2's percentile rule, and reproducing it here would collapse the very
  // difference this handler exists to preserve.
  const double lo = sorted[static_cast<size_t>(h)];
  const double hi = sorted[static_cast<size_t>(n - h - 1)];

  const bool applyLow = !highOnly;
  const bool applyHigh = !lowOnly;

  std::vector<double> out;
  out.reserve(static_cast<size_t>(count));
  for (int64_t i = 0; i < count; ++i) {
    const double v = data[i];
    if (std::isnan(v) || !inSample[static_cast<size_t>(i)]) {
      // missing stays missing; a row outside if/in is not generated at all
      out.push_back(std::numeric_limits<double>::quiet_NaN());
      continue;
    }
    double clamped = v;
    if (applyLow && clamped < lo) clamped = lo;
    if (applyHigh && clamped > hi) clamped = hi;
    out.push_back(clamped);
  }

  const std::string csvPath = mintCsvPath(session.workdir(), "winsor_cox_vals");
  if (!writeValuesCsv(csvPath, out)) {
    return wcError("winsor: could not write the winsorized values");
  }

  // The new column is patched into the REAL head, not into the projection above:
  // the projection carries only the columns this handler fetched, so writing to it
  // would silently drop every other variable in the dataset.
  const std::string outPath = mintScratchPath(session.workdir(), "winsor_cox");
  const CobraRunResult r =
      runCobra({"setcol", "--data", *session.currentHbin(), "--var", genName, "--values", csvPath,
                "--dtype", "f64", "--new", "--out", outPath});
  if (!r.ok) return wcError("winsor: " + cobraFailure(r));
  // BUG-124's torn-write guard, carried from the two other stateless setcol
  // sites (string_generate_replace.cpp, destring.cpp) because the
  // `r.ok` check above does not cover the case it exists for: the engine's
  // writer creates `--out` before it can detect a write failure, and a full
  // scratch volume has twice reached PIET as a ZERO exit code. `session.load`
  // on a path that is not there does not fail -- it records the head and hands
  // the next Datastore open a missing or truncated mapping, which is a crash
  // rather than a diagnostic. This handler never opens a ResidentEligible
  // scope, so it is always on the stateless arm and `--out` is always a real
  // file here; the probe cannot false-positive the way it would on the
  // resident arm, where the router strips `--out` and nothing is written.
  if (!cecon::native_exists(outPath)) {
    return wcError("winsor: failed writing output dataset (disk full or I/O error)");
  }

  session.load(outPath);
  {
    // label var `generate' "`varlist', `which'" -- the ado's own wording
    auto shortNum = [](double x) {
      char b[64];
      std::snprintf(b, sizeof(b), "%.15g", x);
      std::string t = b;
      if (t.rfind("0.", 0) == 0) t.erase(0, 1);
      return t;
    };
    std::string which = haveP ? "Winsorized fraction " + shortNum(pOpt)
                              : "Winsorized extreme " + std::to_string(h);
    if (lowOnly) which += ", low only";
    else if (highOnly) which += ", high only";
    session.varMeta[genName].label = varname + ", " + which;
  }
  // winsor.ado's last r-class command is `qui count if touse`: r(N) is the number of
  // observations it winsorized over.
  eval::replaceRClass(session.eval);
  session.eval.rValues.set("N", static_cast<double>(n));
  eval::declareRPosted(session.eval, "winsor", {"N"});
  // "gen" and not "winsor": the mutation this performed IS a pure add of one new
  // column, which is the branch seedNMissForPureAdd must take for the untouched
  // columns to carry their missing-counts forward.
  return mutationResult(session, "gen", {genName});
}

}  // namespace piet::handlers
