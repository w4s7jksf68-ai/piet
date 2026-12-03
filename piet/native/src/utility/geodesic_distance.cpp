// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "datamgmt/dataset_shape_support.h"
#include "datamgmt/using_dataset.h"
#include "piet/display_hardening.h"
#include "piet/stata_format.h"
#include "piet/handlers/data_values.h"
#include "piet/handlers/observations.h"
#include "piet/user_paths.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "io/win_compat.h"  // cecon::to_native_path / native_unlink
#include "piet/cobra_runner.h"
#include "piet/column_fetch.h"
#include "piet/datastore.h"
#include "piet/eval/errors.h"
#include "piet/eval/pyvalue.h"  // pythonFloatRepr -- round-trippable CSV numerics
#include "piet/eval/session.h"
#include "piet/eval/tokenizer.h"
#include <set>
#include "piet/inrange_filter.h"
#include "piet/mutation_result.h"
#include "piet/scratch_seq.h"
#include "piet/session_state.h"
#include "piet/strutil.h"
#include "piet/twoway_opts.h"  // twoway::layerStyle -- the ONE layer-style rule
#include "graph/graph_extension_internal.h"

namespace {

// geodist. Every one of these is read: gen()/generate() names the column,
// `sphere` selects haversine, `radius()` replaces the sphere's radius, `miles`
// converts the unit.
const piet::eval::OptVocab& kVocabGeodist = piet::eval::registerOptVocab(
    {"geodist"}, {{"generate", "gen", "miles", "sphere", "radius", "ellipsoid"}, {},
                  // geodist.ado's minimum abbreviations: `Generate(g) Ellipsoid(e)`.
                  {{"g", "generate"}, {"ge", "generate"}, {"e", "ellipsoid"}}});

// geonear. Every option of the package's syntax line is read: the version-1 set
// (neighbors, miles, ellipsoid, a, f, ignoreself, radius, nearcount, genstub,
// report, maxbases) and the version-2 set (wide, long, ops, within, limit).
// `maxbases()` is kept by the package only so old do-files still parse; it
// reads it nowhere, and neither does this handler.
const piet::eval::OptVocab& kVocabGeonear = piet::eval::registerOptVocab(
    {"geonear"}, {{"neighbors", "nearcount", "miles", "ellipsoid", "genstub", "a", "f",
                   "ignoreself", "radius", "report", "maxbases", "wide", "long", "ops", "within",
                   "limit"},
                  {},
                  // BUG-430: the minimum abbreviations geonear.ado DECLARES
                  // (`Neighbors`, `NEArcount`, `MIles`, `Ellipsoid`, `Genstub`,
                  // `RAdius`, `Ignoreself`, `REport`, `MAxbases`, `WIDe`, `LOng`,
                  // `Ops`, `WIThin`, `LImit` -- the capitalised stem is the
                  // minimum). Only the ones the prefix rule cannot produce are
                  // listed: `mi`/`nea`/`gen`/`wid`/`wit` already resolve as unique
                  // prefixes, while `n` and `ne` prefix BOTH neighbors and
                  // nearcount (Neighbors' minimum is `n`, NEArcount's is `nea`, so
                  // both mean neighbors -- vs-stata bank 41c5d3c2d42c74d1) and
                  // `e`/`g`/`i`/`o` are below the two-character floor.
                  {{"n", "neighbors"},
                   {"ne", "neighbors"},
                   {"e", "ellipsoid"},
                   {"g", "genstub"},
                   {"i", "ignoreself"},
                   {"o", "ops"},
                   {"ra", "radius"},
                   {"re", "report"}}});

}  // namespace

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace graph_extension_detail;

namespace {

ojson noteBlock(const std::string& text) {
  ojson b;
  b["type"] = "display";
  b["class"] = "note";
  b["text"] = text;
  return b;
}

// ===========================================================================
// cobra plumbing
// ===========================================================================

std::string nextPath(const std::string& workdir, const std::string& prefix) {
  return mintScratchPath(workdir, prefix);
}

CobraError errorFromRaw(const CobraRunResult& r) {
  std::string t = r.stderr_text;
  while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
  try {
    nlohmann::json payload = nlohmann::json::parse(t);
    nlohmann::json err = payload.contains("error") ? payload.at("error") : payload;
    if (err.is_object() && err.contains("message")) {
      return CobraError(err.value("code", std::string("engine_error")),
                        err.at("message").get<std::string>(), err.value("detail", std::string()));
    }
  } catch (const nlohmann::json::exception&) {
  }
  return CobraError("engine_error", t.empty() ? "cobra failed" : t);
}

// Run ONE cobra verb. nullopt = success; otherwise the error BLOCK to return.
// Never a bare parse of stdout_text and never a swallowed rc (IDIOMS).
std::optional<ojson> runVerb(const std::vector<std::string>& args) {
  CobraRunResult cr = runCobra(args);
  if (cr.ok) return std::nullopt;
  CobraError ce = errorFromRaw(cr);
  return gxError(cobraErrorMessage(ce), ce.code);
}

std::optional<std::string> optStrAny(
    const std::vector<std::pair<std::string, eval::OptValue>>& opts,
    std::initializer_list<const char*> keys) {
  for (const char* k : keys) {
    if (auto v = optStr(opts, k)) return v;
  }
  return std::nullopt;
}

// The one-column HEADERLESS payload `cobra setcol` reads: one raw value per
// row, row count == n_rows exactly. String cells are quoted even when they do
// not need it, so a value's own padding survives the trip (BUG-292); an EMPTY
// cell is a bare blank line, the only spelling read_csv_column accepts for a
// missing factor cell.
bool writePayloadCsv(const std::string& path, const std::vector<std::string>& cells, bool quoted) {
  std::ofstream f(cecon::to_native_path(path));
  if (!f) return false;
  for (const auto& c : cells) {
    if (c.empty()) {
      f << "\n";
      continue;
    }
    if (quoted) {
      f << '"';
      for (char ch : c) {
        if (ch == '"') f << '"';
        f << ch;
      }
      f << '"';
    } else {
      f << c;
    }
    f << "\n";
  }
  f.flush();
  return static_cast<bool>(f);
}

// Append ONE new column to `basePath` from a payload written here. `cells` are
// the rendered values ("" == missing); `dtype` is "f64" or "factor".
std::optional<ojson> appendColumn(SessionState& session, const std::string& basePath,
                                  const std::string& var, const std::vector<std::string>& cells,
                                  const std::string& dtype, std::string* outPath) {
  const std::string csvPath = nextPath(session.workdir(), "gxvals") + ".csv";
  registerScratchMint(csvPath);  // BUG-389
  if (!writePayloadCsv(csvPath, cells, dtype == "factor")) {
    cecon::native_unlink(csvPath);
    return gxError("could not write the column payload (disk full or I/O error)", "data_io");
  }
  const std::string out = nextPath(session.workdir(), "gxsetcol");
  if (auto err = runVerb({"setcol", "--data", basePath, "--var", var, "--values", csvPath,
                          "--dtype", dtype, "--new", "--out", out})) {
    cecon::native_unlink(out);
    return err;
  }
  *outPath = out;
  return std::nullopt;
}

// A new variable name has to be legal AND free. Both checks, once, so every
// handler in this file refuses the same things for the same reasons.
ojson newVarGuard(SessionState& session, const std::string& verb, const std::string& newvar) {
  if (!strutil::isValidStataIdentifier(newvar))
    return gxSyntax(verb + ": invalid variable name `" + newvar + "' — " +
                    strutil::stataIdentifierRuleText());
  // BUG-1120: nor is a reserved name one (`geodist ..., gen(_cons)' is "_cons
  // invalid varname" r(198), StataBE 19.5).
  if (strutil::isReservedVarName(newvar))
    return ojson(eval::errorBlock("syntax_error", newvar + " invalid varname", std::nullopt,
                                  std::nullopt, std::nullopt, "r(198)"));
  Datastore* ds = nullptr;
  try {
    ds = session.datastore();
  } catch (const std::exception&) {
    ds = nullptr;
  }
  if (ds != nullptr && ds->has(newvar))
    return gxError(verb + ": variable " + newvar + " already defined", "bad_input");
  return ojson();  // null => no objection
}

// ===========================================================================
// `if`/`in` as a ROW MASK (geodist only)
// ===========================================================================
//
// The registry gives `geodist` allowIf/allowInRange, and it must: Stata's
// geodist takes a qualifier, and the honest reading of `geodist ... if x>0,
// gen(d)` is "compute d where the condition holds, leave it MISSING elsewhere"
// -- the same rule `generate ... if` follows. That needs a ROW-ALIGNED MASK
// over the full frame, not a filtered frame: the column written by
// `setcol --new` has to be exactly as long as the dataset.
//
// `applyIfAndInFilter` (inrange_filter.h) is the shared helper for this
// composition and `cdfplot` below uses it exactly as designed -- but it DROPS
// its materialized row-index column before returning, which is the one thing a
// mask needs. So this is a deliberate small private copy of the same 2-call
// shape (`--bygen IDX=_n` then `--keepif`), with its OWN index-column name so a
// leaked column can be attributed to the command that leaked it, reusing the
// shared `parseInRangeBounds` grammar and the shared `inRangeRejectError`
// wording so a user sees the same two sentences whichever command's `in`
// failed. It runs ONLY when a qualifier is present: no qualifier costs zero
// cobra calls.
constexpr const char* kRowIdx = "__piet_gx_row";

struct MaskResult {
  bool ok = true;
  bool present = false;    // a qualifier was given
  std::vector<char> keep;  // size == nRows, valid iff present && ok
  ojson err;               // valid iff !ok
};

MaskResult qualifierMask(SessionState& session, const std::string& verb,
                         const std::string& basePath, const eval::ParsedCommand& parsed,
                         int64_t nRows) {
  MaskResult r;
  const bool hasIf = parsed.ifExpr.has_value() && !parsed.ifExpr->empty();
  const bool hasIn = parsed.inRange.has_value() && !parsed.inRange->empty();
  if (!hasIf && !hasIn) return r;
  r.present = true;

  std::string pred;
  if (hasIn) {
    InRangeBounds b = parseInRangeBounds(*parsed.inRange, nRows);
    if (!b.ok) {
      InRangeFilterResult f;
      f.ok = false;
      f.negative = b.negative;
      r.ok = false;
      r.err = inRangeRejectError(f, *parsed.inRange, verb);
      return r;
    }
    pred = std::string(kRowIdx) + ">=" + std::to_string(b.a) + " & " + std::string(kRowIdx) +
           "<=" + std::to_string(b.b);
  }
  if (hasIf) pred = pred.empty() ? *parsed.ifExpr : ("(" + pred + ") & (" + *parsed.ifExpr + ")");

  const std::string idxPath = nextPath(session.workdir(), "gxidx");
  if (auto e = runVerb({"eval", "--data", basePath, "--bygen", std::string(kRowIdx) + "=_n",
                        "--out", idxPath})) {
    r.ok = false;
    r.err = *e;
    return r;
  }
  const std::string keptPath = nextPath(session.workdir(), "gxkeep");
  if (auto e = runVerb({"eval", "--data", idxPath, "--keepif", pred, "--out", keptPath})) {
    r.ok = false;
    r.err = *e;
    return r;
  }
  r.keep.assign(static_cast<size_t>(nRows), 0);
  try {
    Datastore kept(keptPath);
    if (!kept.has(kRowIdx)) {
      r.ok = false;
      r.err = gxError(verb + ": internal — the filtered frame lost its row index.", "internal");
      return r;
    }
    const std::vector<double> idx = columnAsDoubles(kept, kRowIdx);
    for (double v : idx) {
      if (std::isnan(v)) continue;
      const long long i = static_cast<long long>(v);
      if (i >= 1 && i <= nRows) r.keep[static_cast<size_t>(i - 1)] = 1;
    }
  } catch (const std::exception& e) {
    r.ok = false;
    r.err = gxError(verb + ": could not read the filtered rows — " + e.what(), "data_io");
    return r;
  }
  return r;
}

// ===========================================================================
// GEODESY
// ===========================================================================
//
// Design decision 2, verbatim: the DEFAULT is Vincenty's inverse solution on
// the WGS84 ellipsoid (a = 6378137 m, f = 1/298.257223563, convergence 1e-12
// on lambda, at most 200 iterations); `sphere` is the haversine great circle
// with R = 6371 km (replaceable by `radius(#)`); `miles` DIVIDES by 1.609344,
// which is what the package writes (see kKmPerMileDivisor).
//
// A NON-CONVERGING PAIR IS MISSING, NEVER A NUMBER. Vincenty's iteration does
// not converge for (near-)antipodal pairs; the classic failure mode of a naive
// port is to fall out of the loop and return whatever the last iterate implied,
// which is a plausible-looking wrong distance. Here the loop reports its own
// failure, the row gets `.`, and the command says how many rows that happened
// to.
//
// MEASURED, not assumed (this file's author ran the arithmetic before writing
// the handler): Seoul (37.5, 127.0) to Busan (35.1, 129.0) is
// 321.218659806 km on this implementation. Haversine with R = 6371 gives
// 321.447921772 km (0.0714% apart), and a plain equirectangular approximation
// gives 321.3 km, so 321.2 is the right neighbourhood and the plan's "≈325.0
// km" Done-When figure is wrong. See this bundle's report; the pin belongs at
// 321.2187, not 325.0.
constexpr double kPi = 3.14159265358979323846;
// 6371 EXACTLY, not the IUGG mean 6371.0088. Read out of the packages
// themselves on 2026-09-04: `geodist` and `geonear` both write
// `local radius 6371` / `scalar R = 6371`. The plan drafted the IUGG value, and
// on the Seoul-Busan pair the two radii differ by 0.000444 km -- far too small
// to see in any rendered output and exactly the kind of constant that gets
// frozen into a golden and never questioned again. The package's number is the
// contract; the more "correct" one would be a silent parity break.
constexpr double kSphereRadiusKm = 6371.0;
// BUG-463 (2026-09-09): this was `0.621371192`, a TRUNCATED reciprocal, and
// geodist writes `local km_to_miles / 1.609344` -- a DIVISION by the
// exact international-mile definition, used at :160, :169 and :294. The two
// differ at relative 3.8e-11: on the Seoul-Busan pair StataBE answers
// 199.59602161268270 and the truncated constant gave 199.59602153644656.
// Inside TOLERANCE.md's rtol 1e-9, so no gate saw it -- and invisible in any
// %9.0g rendering, which is how a wrong low digit survives. The divisor is the
// package's own contract, so divide, and keep the digits it keeps.
constexpr double kKmPerMileDivisor = 1.609344;

double degToRad(double d) { return d * kPi / 180.0; }

// nullopt == did not converge.
std::optional<double> vincentyKm(double lat1, double lon1, double lat2, double lon2,
                                 double a, double f, int& reportedIterations) {
  if (lat1 == lat2 && lon1 == lon2) {
    reportedIterations = 1;
    return 0.0;
  }
  const double b = (1.0 - f) * a;          // semi-minor axis
  const double L = degToRad(lon2 - lon1);
  const double U1 = std::atan((1.0 - f) * std::tan(degToRad(lat1)));
  const double U2 = std::atan((1.0 - f) * std::tan(degToRad(lat2)));
  const double sinU1 = std::sin(U1), cosU1 = std::cos(U1);
  const double sinU2 = std::sin(U2), cosU2 = std::cos(U2);

  double lambda = L;
  double sinSigma = 0.0, cosSigma = 0.0, sigma = 0.0, cos2Alpha = 0.0, cos2SigmaM = 0.0;
  int it = 0;
  for (; it < 200; ++it) {
    const double sinL = std::sin(lambda), cosL = std::cos(lambda);
    const double t1 = cosU2 * sinL;
    const double t2 = cosU1 * sinU2 - sinU1 * cosU2 * cosL;
    sinSigma = std::sqrt(t1 * t1 + t2 * t2);
    if (sinSigma == 0.0) {
      reportedIterations = it + 1;
      return 0.0;
    }
    cosSigma = sinU1 * sinU2 + cosU1 * cosU2 * cosL;
    sigma = std::atan2(sinSigma, cosSigma);
    const double sinAlpha = cosU1 * cosU2 * sinL / sinSigma;
    cos2Alpha = 1.0 - sinAlpha * sinAlpha;
    // Equatorial line: cos^2(alpha) == 0 leaves cos(2 sigma_m) undefined;
    // Vincenty's own note sets it to 0 there.
    cos2SigmaM = (cos2Alpha == 0.0) ? 0.0 : cosSigma - 2.0 * sinU1 * sinU2 / cos2Alpha;
    const double C = f / 16.0 * cos2Alpha * (4.0 + f * (4.0 - 3.0 * cos2Alpha));
    const double lambdaPrev = lambda;
    lambda = L + (1.0 - C) * f * sinAlpha *
                     (sigma + C * sinSigma *
                                  (cos2SigmaM +
                                   C * cosSigma * (-1.0 + 2.0 * cos2SigmaM * cos2SigmaM)));
    if (std::fabs(lambda - lambdaPrev) < 1e-12) break;
  }
  if (it >= 200) return std::nullopt;  // (near-)antipodal: no answer, not a guess
  // geodist counts the increment on the final loop-condition check as well.
  reportedIterations = it + 2;

  const double u2 = cos2Alpha * (a * a - b * b) / (b * b);
  const double A =
      1.0 + u2 / 16384.0 * (4096.0 + u2 * (-768.0 + u2 * (320.0 - 175.0 * u2)));
  const double B = u2 / 1024.0 * (256.0 + u2 * (-128.0 + u2 * (74.0 - 47.0 * u2)));
  const double dSigma =
      B * sinSigma *
      (cos2SigmaM +
       B / 4.0 *
           (cosSigma * (-1.0 + 2.0 * cos2SigmaM * cos2SigmaM) -
            B / 6.0 * cos2SigmaM * (-3.0 + 4.0 * sinSigma * sinSigma) *
                (-3.0 + 4.0 * cos2SigmaM * cos2SigmaM)));
  return b * A * (sigma - dSigma) / 1000.0;  // metres -> km
}

double haversineKm(double lat1, double lon1, double lat2, double lon2, double radiusKm) {
  const double dLat = degToRad(lat2 - lat1);
  const double dLon = degToRad(lon2 - lon1);
  const double s1 = std::sin(dLat / 2.0), s2 = std::sin(dLon / 2.0);
  double h = s1 * s1 + std::cos(degToRad(lat1)) * std::cos(degToRad(lat2)) * s2 * s2;
  if (h > 1.0) h = 1.0;  // rounding guard: asin's domain
  if (h < 0.0) h = 0.0;
  return 2.0 * radiusKm * std::asin(std::sqrt(h));
}

// How a pair of coordinates becomes ONE number, for BOTH geo verbs -- one
// function, so `geodist` and `geonear` cannot answer the same question with
// different arithmetic.
struct GeoMode {
  bool sphere = false;           // haversine instead of Vincenty
  double ellipsoidA = 6378137.0;               // ellipsoid(a, f): the semi-major axis, metres
  double ellipsoidF = 1.0 / 298.257223563;     // and its flattening
  double radiusKm = kSphereRadiusKm;
  bool miles = false;
};

struct GeoOutcome {
  double value = std::numeric_limits<double>::quiet_NaN();
  bool badLatitude = false;   // |lat| > 90
  bool noConverge = false;    // Vincenty gave up
  int reportedIterations = 0;
};

GeoOutcome geoDistance(double lat1, double lon1, double lat2, double lon2, const GeoMode& mode) {
  GeoOutcome r;
  if (std::isnan(lat1) || std::isnan(lon1) || std::isnan(lat2) || std::isnan(lon2)) return r;
  // Edge case from the plan: a latitude outside [-90, 90] is not a place. It
  // becomes missing plus a note -- never a number the formula would happily
  // produce from a transposed lat/lon pair.
  if (std::fabs(lat1) > 90.0 || std::fabs(lat2) > 90.0) {
    r.badLatitude = true;
    return r;
  }
  double km;
  if (mode.sphere) {
    km = haversineKm(lat1, lon1, lat2, lon2, mode.radiusKm);
  } else {
    auto v = vincentyKm(lat1, lon1, lat2, lon2, mode.ellipsoidA, mode.ellipsoidF,
                       r.reportedIterations);
    if (!v.has_value()) {
      r.noConverge = true;
      return r;
    }
    km = *v;
  }
  r.value = mode.miles ? km / kKmPerMileDivisor : km;
  return r;
}

// `sphere` / `radius()` / `miles`, read once for both verbs. Returns an error
// block through `err` when radius() is not a positive number.
bool readGeoMode(const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                 const std::string& verb, bool allowSphere, GeoMode* mode, ojson* err) {
  if (allowSphere) mode->sphere = hasFlag(opts, "sphere");
  mode->miles = hasFlag(opts, "miles");
  if (allowSphere)
    if (auto ell = optStr(opts, "ellipsoid")) {
      // ellipsoid(a, f^-1): the semi-major axis in metres and the RECIPROCAL of the flattening
      // (WGS84 is ellipsoid(6378137, 298.257223563)); the help text calls the second number "the
      // flattening", but the command takes its reciprocal (vs-stata bank 068c26c0a4c11554:
      // ellipsoid(6378137,.0033528107) reads as f^-1 = .00335 and every pair fails to converge).
      std::string t = *ell;
      for (char& c : t)
        if (c == ',') c = ' ';
      std::istringstream in(t);
      std::string sa, sf, extra;
      double av = 0.0, fv = 0.0;
      if (!(in >> sa >> sf) || (in >> extra) || !parseStrictDouble(sa, &av) ||
          !parseStrictDouble(sf, &fv)) {
        *err = ojson(eval::errorBlock("syntax_error",
                                      "the reference ellipsoid parameters (a,f^-1) are not numbers",
                                      std::nullopt, std::nullopt, std::nullopt, "r(198)"));
        return false;
      }
      if (fv == 0.0) {
        *err = gxSyntax(verb + ": ellipsoid(" + *ell + ") has a zero reciprocal flattening.");
        return false;
      }
      fv = 1.0 / fv;
      mode->ellipsoidA = av;
      mode->ellipsoidF = fv;
    }
  if (auto rad = optStr(opts, "radius")) {
    double v = 0.0;
    if (!parseStrictDouble(*rad, &v) || !(v > 0.0)) {
      *err = gxSyntax(verb + ": radius() must be a positive number of kilometres, got `" + *rad +
                      "'.");
      return false;
    }
    mode->radiusKm = v;
    mode->sphere = true;  // a radius is a sphere's radius; the ellipsoid has none
  }
  return true;
}

}  // namespace

// ===========================================================================
// geodist
// ===========================================================================
//
// `geodist lat1 lon1 lat2 lon2, gen(newvar) [miles sphere radius(#)]`. Each of
// the four arguments is EITHER a variable name OR a numeric literal, so
// `geodist 37.5 127.0 lat lon, gen(d)` (a fixed origin against a column of
// destinations) works the same way as four columns. Missing propagates: any
// missing coordinate gives a missing distance, and missing is `.`, never 0.
ojson runGeodist(const eval::ParsedCommand& parsed, SessionState& session) {
  const std::string kCmd = "geodist";
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabGeodist.known,
                                            kVocabGeodist.unimplemented))
    return ojson(*err);
  if (parsed.weightType.has_value() && !parsed.weightType->empty()) {
    return ojson(eval::unsupportedOption(
        *parsed.weightType + "=" + parsed.weightVar.value_or(""),
        "`geodist` computes a distance per observation; weights do not enter it."));
  }
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  if (parsed.varlist.size() != 4) {
    return gxSyntax(kCmd +
                    ": syntax is `geodist lat1 lon1 lat2 lon2, generate(newvar) [miles sphere "
                    "radius(#)]` — four coordinate arguments, each a variable or a number.");
  }
  const std::optional<std::string> genOpt = optStrAny(parsed.opts, {"generate", "gen"});

  GeoMode mode;
  ojson modeErr;
  if (!readGeoMode(parsed.opts, kCmd, /*allowSphere=*/true, &mode, &modeErr)) return modeErr;

  // Each argument: a literal, or a column name to fetch.
  struct Arg {
    bool constant = false;
    double value = 0.0;
    std::string var;
  };
  std::vector<Arg> args(4);
  std::vector<std::string> wanted;
  for (size_t i = 0; i < 4; ++i) {
    const std::string tok = trimOf(dequote(trimOf(parsed.varlist[i])));
    double v = 0.0;
    if (parseStrictDouble(tok, &v)) {
      args[i].constant = true;
      args[i].value = v;
    } else {
      args[i].var = tok;
      wanted.push_back(tok);
    }
  }

  // BUG-426: geodist has TWO shapes and this handler had one. With four LITERAL
  // coordinates it is the IMMEDIATE form — a calculator: it prints the distance,
  // returns r(distance), and writes no column (geodist.ado's own `if
  // "`generate'" == "" ... display` arm). generate() is then an ERROR (Stata
  // r(198)), not an alternative. With variables it writes a column and
  // generate() is required. PIET had it exactly inverted: literals+generate()
  // was accepted (writing a constant column) and the calculator form refused.
  const bool immediate = args[0].constant && args[1].constant && args[2].constant &&
                         args[3].constant;
  if (immediate) {
    if (genOpt.has_value() && !genOpt->empty()) {
      return gxSyntax(kCmd +
                      ": generate() is not allowed with four literal coordinates — that is the "
                      "immediate form, which returns the distance in r(distance).");
    }
    const GeoOutcome o = geoDistance(args[0].value, args[1].value, args[2].value, args[3].value,
                                     mode);
    if (o.badLatitude) {
      // geodist.ado checks the literals: `latitude 1 must be between -90 and 90`, r(198).
      return ojson(eval::errorBlock("syntax_error",
                                    std::string("latitude ") + (std::fabs(args[0].value) > 90.0 ? "1" : "2") +
                                        " must be between -90 and 90",
                                    std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    }
    eval::replaceRClass(session.eval);
    session.eval.rValues.set("distance", o.value);
    if (o.reportedIterations > 0) {
      session.eval.rValues.set("iterations", o.reportedIterations);
      eval::declareRPosted(session.eval, kCmd, {"distance", "iterations"});
    } else {
      eval::declareRPosted(session.eval, kCmd, {"distance"});
    }
    // Stata's own %12.0g rendering of the immediate form's one number.
    ojson blk;
    blk["type"] = "display";
    blk["text"] = piet::fmtStataDefaultG(o.value);
    return blk;
  }
  if (!genOpt.has_value() || genOpt->empty())
    return gxSyntax(kCmd + ": generate() is required — geodist writes its distance to a new "
                           "variable.");
  const std::string newvar = *genOpt;
  if (!session.hasData()) return ojson(eval::noDataLoaded());
  ojson guard = newVarGuard(session, kCmd, newvar);
  if (!guard.is_null()) return guard;

  ReadFrame rf(session, wanted);
  Datastore* ds = rf.get();
  if (ds == nullptr)
    return gxError(kCmd + ": could not read the data" + (rf.why().empty() ? "" : " — " + rf.why()),
                   "data_io");
  const int64_t nRows = ds->nRows();

  std::vector<std::vector<double>> cols(4);
  for (size_t i = 0; i < 4; ++i) {
    if (args[i].constant) continue;
    if (!ds->has(args[i].var))
      return ojson(eval::errorBlock("syntax_error",
                                    "Was expecting a number or a numeric scalar instead of -" +
                                        args[i].var + "-",
                                    std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    if (ds->dtype(args[i].var) == "factor") {
      return gxError(kCmd + ": `" + args[i].var +
                     "' is a string variable; a coordinate has to be numeric.");
    }
    cols[i] = columnAsDoubles(*ds, args[i].var);
  }

  // The mask is evaluated over the WHOLE frame (an `if` may name variables the
  // §38 projection above never fetched), and it is handed to `cobra eval`, so
  // the base has to be a path that EXISTS -- `session.datastore()` is what
  // guarantees a virtual head has been materialized. Only paid for when a
  // qualifier is actually present.
  std::string maskBase;
  if ((parsed.ifExpr.has_value() && !parsed.ifExpr->empty()) ||
      (parsed.inRange.has_value() && !parsed.inRange->empty())) {
    Datastore* full = nullptr;
    try {
      full = session.datastore();
    } catch (const std::exception& e) {
      return gxError(kCmd + ": could not read the data — " + e.what(), "data_io");
    }
    if (full == nullptr) return ojson(eval::noDataLoaded());
    maskBase = full->path();
  }
  MaskResult mask = qualifierMask(session, kCmd, maskBase, parsed, nRows);
  if (!mask.ok) return mask.err;

  std::vector<std::string> cells;
  cells.reserve(static_cast<size_t>(nRows));
  int64_t nMissing = 0, nBadLat = 0, nNoConverge = 0;
  for (int64_t r = 0; r < nRows; ++r) {
    if (mask.present && mask.keep[static_cast<size_t>(r)] == 0) {
      // Outside the qualifier: missing, exactly like `gen ... if`. Counted as a
      // missing value generated for the same reason Stata counts it -- the
      // column really does have a missing value in that row.
      cells.emplace_back();
      ++nMissing;
      continue;
    }
    double v[4];
    for (size_t i = 0; i < 4; ++i)
      v[i] = args[i].constant ? args[i].value : cols[i][static_cast<size_t>(r)];
    const GeoOutcome o = geoDistance(v[0], v[1], v[2], v[3], mode);
    if (o.badLatitude) ++nBadLat;
    if (o.noConverge) ++nNoConverge;
    if (std::isnan(o.value)) ++nMissing;
    cells.push_back(numCell(o.value));
  }

  std::string out;
  if (auto err = appendColumn(session, *session.currentHbin(), newvar, cells, "f64", &out))
    return *err;
  session.load(out);

  ojson blocks = ojson::array();
  blocks.push_back(mutationResult(session, "gen", {newvar}));
  if (nMissing > 0) {
    blocks.push_back(noteBlock("(" + std::to_string(nMissing) + " missing value" +
                               (nMissing == 1 ? "" : "s") + " generated)"));
  }
  if (nBadLat > 0) {
    blocks.push_back(noteBlock("(" + kCmd + ": " + std::to_string(nBadLat) + " observation" +
                               (nBadLat == 1 ? " has a latitude" : "s have a latitude") +
                               " outside [-90, 90] — those distances are missing)"));
  }
  if (nNoConverge > 0) {
    blocks.push_back(noteBlock(
        "(" + kCmd + ": Vincenty's iteration did not converge for " + std::to_string(nNoConverge) +
        " (near-)antipodal pair" + (nNoConverge == 1 ? "" : "s") +
        " — those distances are missing. `sphere` gives an approximate answer for them.)"));
  }
  return blocks;
}

// ===========================================================================
// geonear
// ===========================================================================
//
// `geonear baseid lat lon using FILE, neighbors(nborid nlat nlon) [options]`
// finds, for every base location, its nearest neighbor locations in the using
// file. Two result layouts:
//   wide (default): 2k new columns on the master -- <stub>[#] holds the
//     neighbor id and <unit>_to_<stub>[#] its distance; the stub is nid unless
//     genstub(); the # suffix appears only when nearcount(k) > 1;
//   long: the data become one row per (base, neighbor) pair, the nearcount()
//     nearest and every neighbor within(), sorted by base, distance, neighbor.
//
// THE PACKAGE'S OWN SEARCH, NOT A BRUTE-FORCE ONE. geonear does not compare
// every pair. It reduces both files to unique locations (sorted by id), then
// searches by REGION: the region's midpoint is the middle of its bases'
// latitude and longitude ranges; a neighbor is kept only within
// 2*(midpoint -> farthest base) + (midpoint -> minnbor-th nearest neighbor)
// (or farthest + within() when that is larger); a region whose
// bases*neighbors reaches ops() (and has more than 10 of each) is split in two
// along its longer side and each half is searched again, the upper half first.
// In a finished region the nearest are taken one base at a time (more
// neighbors than bases) or by sweeping the neighbors through every base (no
// more neighbors than bases), and the long form keeps every pair.
//
// Why emulate the search instead of comparing all pairs: two things the user
// can see depend on it. (1) TIES: in the per-base pass a tie goes to the
// neighbor that comes first in the region's neighbor ORDER, and that order is
// the id order when one neighbor is wanted but the order of distance from the
// region's MIDPOINT when more are (the minnbor-th nearest is found by sorting
// on that distance). (2) STORED RESULTS: the package publishes no r() of its
// own; what r() holds afterwards is whatever its last internal r-class command
// left -- the `summarize` that picked the last neighbor of the last base, the
// `count` of a sweep, a midpoint-distance `summarize`, the convergence flag of
// the ellipsoid iteration, or the progress line's time string -- plus the
// elapsed-time timer's r(t56)/r(nt56). The vs-stata bank records them (e.g.
// 3cc5f243319c96e4: r(N)=1, r(min)=r(max)=4, the 4th neighbor in the
// region's order is base 4's nearest; b4acd7acfe991f71: r(N)=4, the bases'
// distances from the midpoint). Recomputing summaries over a global search
// would publish different numbers, so the search itself is reproduced.
//
// Distances are the package's: the haversine on the unit sphere scaled by
// radius() (6371 km by default) on angles converted to radians first, or
// Vincenty's inverse solution on the ellipsoid a()/f() (WGS 1984 by default)
// iterated at most 24 times to |dlambda| <= 1e-12, a pair that has not
// converged by then being missing. Stata's missing-value rules are applied
// wherever the package compares or takes a max() with a value that can be
// missing.
//
// A HARD PAIR CAP of 5e7 base*neighbor locations is kept from the first
// version of this handler: over it the command refuses before any work.
namespace {

constexpr double kGnKmPerMile = 1.609344;
constexpr double kGnNaN = std::numeric_limits<double>::quiet_NaN();

bool gnMiss(double v) { return std::isnan(v); }
// A value Stata would hold as missing: anything that is not a finite double.
double gnFin(double v) { return std::isfinite(v) ? v : kGnNaN; }
// Stata's `<`, `<=`, `==` and max(): missing is larger than every number.
bool gnLT(double a, double b) {
  if (gnMiss(a)) return false;
  if (gnMiss(b)) return true;
  return a < b;
}
bool gnLE(double a, double b) {
  if (gnMiss(b)) return true;
  if (gnMiss(a)) return false;
  return a <= b;
}
bool gnEQ(double a, double b) {
  if (gnMiss(a) || gnMiss(b)) return gnMiss(a) && gnMiss(b);
  return a == b;
}
double gnMax(double a, double b) {
  if (gnMiss(a)) return b;
  if (gnMiss(b)) return a;
  return a > b ? a : b;
}

// What r() holds: the last r-class command the package ran.
struct GnRState {
  enum class Kind { None, Summ, Count, Hms } kind = Kind::None;
  double n = 0, sumw = 0, sum = 0, mean = kGnNaN, min = kGnNaN, max = kGnNaN;
  std::string hms;
  // `timer list` ADDS r(t56) and r(nt56) to whatever r() holds; the next
  // r-class command (which resets this whole struct) drops them again.
  bool hasTimer = false;
  double t56 = 0.0, nt56 = 0.0;
};

// `summarize v, meanonly` over the non-missing values.
void gnSummarize(GnRState& r, const std::vector<double>& v) {
  long double s = 0;
  long long n = 0;
  double mn = kGnNaN, mx = kGnNaN;
  for (double x : v) {
    if (gnMiss(x)) continue;
    ++n;
    s += x;
    if (n == 1 || x < mn) mn = x;
    if (n == 1 || x > mx) mx = x;
  }
  r = GnRState();
  r.kind = GnRState::Kind::Summ;
  r.n = static_cast<double>(n);
  r.sumw = r.n;
  r.sum = static_cast<double>(s);
  r.mean = n > 0 ? static_cast<double>(s / static_cast<long double>(n)) : kGnNaN;
  r.min = mn;
  r.max = mx;
}

// One unique location: its id (number or text) and its coordinates in radians.
struct GnLoc {
  double idNum = kGnNaN;
  std::string idStr;
  double lat = 0.0, lon = 0.0;
};
struct GnSide {
  bool str = false;
  std::vector<GnLoc> locs;  // ascending id
};

int gnIdCmp(const GnLoc& a, const GnLoc& b, bool str) {
  if (str) {
    const int c = a.idStr.compare(b.idStr);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
  }
  return a.idNum < b.idNum ? -1 : (a.idNum > b.idNum ? 1 : 0);
}
bool gnSameId(const GnLoc& b, const GnLoc& n, bool str) {
  return str ? b.idStr == n.idStr : b.idNum == n.idNum;
}

// The haversine central angle on the unit sphere, written the way the package
// writes it: sin((B-A)/2)^2 + cos(A)*cos(B)*sin((lonB-lonA)/2)^2, min(1, sqrt).
//
// Both distance functions round every product and sum separately, as Stata's
// expression evaluator does: a fused multiply-add moves a short arc by up to
// ~50 ulp through the cancellation in Vincenty's sin(sigma) (vs-stata bank
// 0f89c7d83691e763, base 1: 0x1.c9e7b5996491ap+5 km; contracted ...648ec). The
// pragma is scoped to these two bodies so geodist's arithmetic is unchanged.
double gnHaversine(double latA, double lonA, double latB, double lonB) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
  const double s1 = std::sin((latB - latA) / 2.0);
  const double s2 = std::sin((lonB - lonA) / 2.0);
  const double h = s1 * s1 + std::cos(latA) * std::cos(latB) * (s2 * s2);
  double q = gnFin(std::sqrt(h));
  // Stata's min() skips a missing argument.
  if (gnMiss(q) || q > 1.0) q = 1.0;
  return gnFin(2.0 * std::asin(q));
}

// Vincenty's inverse solution as the package iterates it, in km. `cont` comes
// back true when the 24 iterations ran out before |dlambda| <= 1e-12 -- the
// distance is then missing, and the flag is what the package's convergence
// `summarize` sees.
double gnVincenty(double lat1, double lon1, double lat2, double lon2, double a, double f,
                  bool* contOut) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
  const double b = a - a * f;
  const double L = gnFin(lon2 - lon1);
  double lambda = L;
  const double U1 = gnFin(std::atan((1.0 - f) * std::tan(lat1)));
  const double U2 = gnFin(std::atan((1.0 - f) * std::tan(lat2)));
  const double sinU1 = gnFin(std::sin(U1)), sinU2 = gnFin(std::sin(U2));
  const double cosU1 = gnFin(std::cos(U1)), cosU2 = gnFin(std::cos(U2));
  double sinSigma = kGnNaN, cosSigma = kGnNaN, sigma = kGnNaN, sinAlpha = kGnNaN;
  double cosSqAlpha = kGnNaN, cos2SigmaM = kGnNaN, C = kGnNaN, lambdaOld = kGnNaN;
  bool cont = true;
  for (int iter = 1; iter < 25 && cont; ++iter) {
    const double t1 = cosU2 * std::sin(lambda);
    const double t2 = cosU1 * sinU2 - sinU1 * cosU2 * std::cos(lambda);
    sinSigma = gnFin(std::sqrt(t1 * t1 + t2 * t2));
    if (sinSigma == 0.0) {  // co-incident points leave the iteration here
      cont = false;
      break;
    }
    cosSigma = gnFin(sinU1 * sinU2 + cosU1 * cosU2 * std::cos(lambda));
    sigma = gnFin(std::atan2(sinSigma, cosSigma));
    sinAlpha = gnFin(cosU1 * cosU2 * std::sin(lambda) / sinSigma);
    cosSqAlpha = gnFin(1.0 - sinAlpha * sinAlpha);
    cos2SigmaM = gnFin(cosSigma - 2.0 * sinU1 * sinU2 / cosSqAlpha);
    if (cosSqAlpha == 0.0) cos2SigmaM = 0.0;  // both points on the equator
    lambdaOld = lambda;
    C = gnFin(f / 16.0 * cosSqAlpha * (4.0 + f * (4.0 - 3.0 * cosSqAlpha)));
    lambda = gnFin(L + (1.0 - C) * f * sinAlpha *
                           (sigma + C * sinSigma *
                                        (cos2SigmaM +
                                         C * cosSigma * (-1.0 + 2.0 * (cos2SigmaM * cos2SigmaM)))));
    if (std::fabs(lambda - lambdaOld) <= 1e-12) cont = false;
  }
  *contOut = cont;
  const double uSq = gnFin(cosSqAlpha * (a * a - b * b) / (b * b));
  const double A =
      gnFin(1.0 + uSq / 16384.0 * (4096.0 + uSq * (-768.0 + uSq * (320.0 - 175.0 * uSq))));
  const double B = gnFin(uSq / 1024.0 * (256.0 + uSq * (-128.0 + uSq * (74.0 - 47.0 * uSq))));
  const double deltaSigma = gnFin(
      B * sinSigma *
      (cos2SigmaM + B / 4.0 *
                        (cosSigma * (-1.0 + 2.0 * (cos2SigmaM * cos2SigmaM)) -
                         B / 6.0 * cos2SigmaM * (-3.0 + 4.0 * (sinSigma * sinSigma)) *
                             (-3.0 + 4.0 * (cos2SigmaM * cos2SigmaM)))));
  double d = gnFin(b * A * (sigma - deltaSigma) / 1000.0);
  if (sinSigma == 0.0) d = 0.0;
  if (cont) d = kGnNaN;
  return d;
}

// One coordinate column as read: numbers, or text when the variable is a string
// (the package only finds out it is not numeric after its other checks).
struct GnCoord {
  bool str = false;
  std::vector<double> num;
  std::vector<std::string> text;
  bool miss(size_t i) const { return str ? text[i].empty() : gnMiss(num[i]); }
  bool same(size_t a, size_t b) const { return str ? text[a] == text[b] : num[a] == num[b]; }
  bool less(size_t a, size_t b) const { return str ? text[a] < text[b] : num[a] < num[b]; }
};

// The reduction of one file to unique locations, with the package's checks in
// its order: a location must be constant within its id, at least one must be
// left, and only then must the coordinates be numeric. 0 = ok; otherwise the
// return code and *msg. `r` follows the two range-check summaries.
int gnPrepLocations(const std::string& loctype, const std::string& idName,
                    const std::string& latName, const std::string& lonName, bool idStr,
                    const std::vector<double>& idNum, const std::vector<std::string>& idText,
                    const GnCoord& latC, const GnCoord& lonC, GnSide* out, GnRState* r,
                    std::string* msg) {
  out->str = idStr;
  out->locs.clear();
  const size_t n = latC.str ? latC.text.size() : latC.num.size();
  std::vector<size_t> rows;
  for (size_t i = 0; i < n; ++i) {
    const bool idMiss = idStr ? idText[i].empty() : gnMiss(idNum[i]);
    if (idMiss || latC.miss(i) || lonC.miss(i)) continue;
    rows.push_back(i);
  }
  auto idLess = [&](size_t a, size_t b) {
    if (idStr) return idText[a] < idText[b];
    return idNum[a] < idNum[b];
  };
  auto idEqual = [&](size_t a, size_t b) {
    return idStr ? idText[a] == idText[b] : idNum[a] == idNum[b];
  };
  std::stable_sort(rows.begin(), rows.end(), [&](size_t a, size_t b) {
    if (!idEqual(a, b)) return idLess(a, b);
    if (!latC.same(a, b)) return latC.less(a, b);
    return lonC.less(a, b);
  });
  std::vector<size_t> firsts;
  for (size_t k = 0; k < rows.size(); ++k) {
    if (k > 0 && idEqual(rows[k], firsts.back())) {
      if (!latC.same(rows[k], firsts.back()) || !lonC.same(rows[k], firsts.back())) {
        *msg = latName + " or " + lonName + " not constant within " + idName + " group";
        return 459;
      }
      continue;
    }
    firsts.push_back(rows[k]);
  }
  if (firsts.empty()) {
    *msg = "no observation for " + loctype + " locations";
    return 459;
  }
  if (latC.str || lonC.str) {
    *msg = "lat/lon variables not numeric for " + loctype + " locations";
    return 7;
  }
  const std::vector<double>& lat = latC.num;
  const std::vector<double>& lon = lonC.num;
  std::vector<double> v;
  v.reserve(firsts.size());
  for (size_t i : firsts) v.push_back(lat[i]);
  gnSummarize(*r, v);
  if (r->max > 90.0 || r->min < -90.0) {
    *msg = loctype + " latitude var " + latName + " must be between -90 and 90";
    return 198;
  }
  v.clear();
  for (size_t i : firsts) v.push_back(lon[i]);
  gnSummarize(*r, v);
  if (r->max > 180.0 || r->min < -180.0) {
    *msg = loctype + " longitude var " + lonName + " must be between -180 and 180";
    return 198;
  }
  for (size_t i : firsts) {
    GnLoc g;
    if (idStr)
      g.idStr = idText[i];
    else
      g.idNum = idNum[i];
    // Degrees to radians as Stata evaluates the package's `lat * _pi / 180`:
    // the bank's distances match x * (pi/180) to the last bit and miss
    // (x * pi) / 180 by up to ~100 ulp, because a short arc is the difference
    // of two converted angles (vs-stata bank 3cc5f243319c96e4: base 3 to its
    // nearest neighbor is 0x1.bcc79ad9adf93p+5 km; (x*pi)/180 gives ...adff7).
    g.lat = lat[i] * (kPi / 180.0);
    g.lon = lon[i] * (kPi / 180.0);
    out->locs.push_back(std::move(g));
  }
  return 0;
}

std::string gnFixed(double v, int width, int prec, bool group, bool left) {
  fmt::StataFmtSpec sp;
  sp.hasWidth = true;
  sp.width = width;
  sp.prec = prec;
  sp.conv = 'f';
  sp.groupThousands = group;
  sp.leftJustify = left;
  if (gnMiss(v)) return fmt::padToField(".", sp);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
  return fmt::padToField(fmt::renderValue(v, sp).value_or(std::string(buf)), sp);
}

// Pad `s` with blanks to Stata's _col(c): the next character lands in column c.
void gnCol(std::string& s, size_t c) {
  if (s.size() < c - 1) s.append(c - 1 - s.size(), ' ');
}

struct GnRun {
  // settings
  bool wide = true, sphere = true, ignore = false;
  long long nearcount = 1;
  double limit = kGnNaN;  // missing == no limit()
  double dwithin = 0.0;   // km
  double ops = 15000.0;
  double report = 10.0;
  double R = kSphereRadiusKm;
  double ellA = 6378137.0, ellF = 1.0 / 298.257223563;
  const GnSide* base = nullptr;
  const GnSide* nbor = nullptr;
  double baseN = 0.0;
  // running totals, as the package keeps them
  double nregion = 0.0, ndone = 0.0, sumOps = 0.0, rtime = 0.0;
  std::chrono::steady_clock::time_point t0;
  GnRState r;
  std::vector<std::string> reportLines;
  // wide results: [j][base index] -> neighbor index (-1 = none) and distance
  std::vector<std::vector<long long>> idc;
  std::vector<std::vector<double>> cd;
  // long results
  struct Pair {
    size_t b, n;
    double d;
  };
  std::vector<Pair> pairs;
  bool longHasPairVars = false;  // some region had neighbors left to pair
  // ignoreself compares a base id with a neighbor id inside the first region
  // that has neighbors: a string against a number stops the run there, r(109).
  bool typeMismatch = false;
  bool idsComparable() {
    if (ignore && base->str != nbor->str) typeMismatch = true;
    return !typeMismatch;
  }

  // The timer's reading: seconds at Stata's millisecond resolution.
  double elapsed() const {
    const double s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return std::round(s * 1000.0) / 1000.0;
  }

  double dist(const GnLoc& A, const GnLoc& B, bool scaleByR, bool* cont) const {
    if (sphere) {
      *cont = false;
      const double c = gnHaversine(A.lat, A.lon, B.lat, B.lon);
      return scaleByR ? gnFin(c * R) : c;
    }
    return gnVincenty(A.lat, A.lon, B.lat, B.lon, ellA, ellF, cont);
  }

  // The package's convergence summary after an ellipsoid pass.
  void contSummary(const std::vector<double>& cont) {
    if (!sphere) gnSummarize(r, cont);
  }

  bool idBefore(size_t a, size_t b) const {
    return gnIdCmp(nbor->locs[a], nbor->locs[b], nbor->str) < 0;
  }

  void baseWide(const std::vector<size_t>& fb, const std::vector<size_t>& fn);
  void baseLong(const std::vector<size_t>& fb, const std::vector<size_t>& fn);
  void region(const std::vector<size_t>& fb, const std::vector<size_t>& fn);
};

void GnRun::baseWide(const std::vector<size_t>& fb, const std::vector<size_t>& fn) {
  const size_t nb = fb.size(), nn = fn.size();
  const size_t K = static_cast<size_t>(nearcount);
  bool c = false;
  if (nn > nb) {
    // More neighbors than bases: one base at a time, the nearest k by repeated
    // minimum. A tie goes to the first row of the region's neighbor order.
    // The loop's length is a `count` of the bases first.
    r = GnRState();
    r.kind = GnRState::Kind::Count;
    r.n = static_cast<double>(nb);
    std::vector<double> d(nn), cont(nn), nobs;
    for (size_t i = 0; i < nb; ++i) {
      const GnLoc& B = base->locs[fb[i]];
      for (size_t k = 0; k < nn; ++k) {
        d[k] = dist(B, nbor->locs[fn[k]], false, &c);
        cont[k] = c ? 1.0 : 0.0;
      }
      contSummary(cont);
      if (ignore && !idsComparable()) return;
      if (ignore)
        for (size_t k = 0; k < nn; ++k)
          if (gnSameId(B, nbor->locs[fn[k]], base->str)) d[k] = kGnNaN;
      for (size_t j = 0; j < K; ++j) {
        gnSummarize(r, d);
        const double m = r.min;
        nobs.clear();
        for (size_t k = 0; k < nn; ++k)
          if (gnEQ(d[k], m)) nobs.push_back(static_cast<double>(k + 1));
        gnSummarize(r, nobs);
        if (gnMiss(r.min)) continue;  // unreachable: some row always equals the minimum
        const size_t pick = static_cast<size_t>(r.min) - 1;
        idc[j][fb[i]] = static_cast<long long>(fn[pick]);
        cd[j][fb[i]] = d[pick];
        d[pick] = kGnNaN;
      }
    }
    return;
  }
  // No more neighbors than bases: every neighbor, in the region's order, is
  // offered to all bases and bubbled into each base's sorted top k. A tie keeps
  // the neighbor that came first.
  r = GnRState();
  r.kind = GnRState::Kind::Count;
  r.n = static_cast<double>(nn);
  std::vector<std::vector<long long>> id(K, std::vector<long long>(nb, -1));
  std::vector<std::vector<double>> dd(K, std::vector<double>(nb, kGnNaN));
  std::vector<double> d(nb), cont(nb);
  for (size_t i = 0; i < nn; ++i) {
    const GnLoc& N = nbor->locs[fn[i]];
    for (size_t k = 0; k < nb; ++k) {
      d[k] = dist(N, base->locs[fb[k]], false, &c);
      cont[k] = c ? 1.0 : 0.0;
    }
    contSummary(cont);
    if (ignore && !idsComparable()) return;
    if (ignore)
      for (size_t k = 0; k < nb; ++k)
        if (gnSameId(base->locs[fb[k]], N, base->str)) d[k] = kGnNaN;
    for (size_t k = 0; k < nb; ++k) {
      if (gnLT(d[k], dd[K - 1][k])) {
        id[K - 1][k] = static_cast<long long>(fn[i]);
        dd[K - 1][k] = d[k];
      }
    }
    for (size_t jj = K - 1; jj >= 1; --jj) {
      const size_t j = jj - 1;
      for (size_t k = 0; k < nb; ++k) {
        if (gnLT(dd[jj][k], dd[j][k])) {
          std::swap(id[jj][k], id[j][k]);
          std::swap(dd[jj][k], dd[j][k]);
        }
      }
    }
  }
  for (size_t j = 0; j < K; ++j)
    for (size_t k = 0; k < nb; ++k) {
      idc[j][fb[k]] = id[j][k];
      cd[j][fb[k]] = dd[j][k];
    }
}

void GnRun::baseLong(const std::vector<size_t>& fb, const std::vector<size_t>& fn) {
  if (fn.empty()) return;  // the region leaves only an empty neighbor id column
  longHasPairVars = true;
  struct P {
    size_t b, n;
    double d;
  };
  std::vector<P> all;
  all.reserve(fb.size() * fn.size());
  std::vector<double> cont;
  cont.reserve(fb.size() * fn.size());
  bool c = false;
  for (size_t bi : fb)
    for (size_t ni : fn) {
      all.push_back({bi, ni, dist(base->locs[bi], nbor->locs[ni], true, &c)});
      cont.push_back(c ? 1.0 : 0.0);
    }
  contSummary(cont);
  if (ignore && !idsComparable()) return;
  if (ignore) {
    std::vector<P> kept;
    for (const auto& p : all)
      if (!gnSameId(base->locs[p.b], nbor->locs[p.n], base->str)) kept.push_back(p);
    all.swap(kept);
  }
  // Order by base id, then distance (missing last), then neighbor id.
  std::stable_sort(all.begin(), all.end(), [&](const P& x, const P& y) {
    const int ib = gnIdCmp(base->locs[x.b], base->locs[y.b], base->str);
    if (ib != 0) return ib < 0;
    if (gnLT(x.d, y.d)) return true;
    if (gnLT(y.d, x.d)) return false;
    return idBefore(x.n, y.n);
  });
  size_t k = 0;
  long long rank = 0, kept = 0;
  for (size_t i = 0; i < all.size(); ++i) {
    if (i == 0 || all[i].b != all[i - 1].b) rank = 0, kept = 0;
    ++rank;
    const bool selected = nearcount > 0 ? (rank <= nearcount || gnLE(all[i].d, dwithin))
                                        : gnLE(all[i].d, dwithin);
    if (!selected) continue;
    ++kept;
    if (!gnMiss(limit) && static_cast<double>(kept) > limit) continue;
    all[k++] = all[i];
  }
  all.resize(k);
  for (const auto& p : all) pairs.push_back({p.b, p.n, p.d});
}

void GnRun::region(const std::vector<size_t>& fb, const std::vector<size_t>& fn) {
  const size_t nBase = fb.size();
  std::vector<double> v(nBase);
  for (size_t i = 0; i < nBase; ++i) v[i] = base->locs[fb[i]].lat;
  gnSummarize(r, v);
  const double minlat = r.min, maxlat = r.max, midlat = (minlat + maxlat) / 2.0;
  for (size_t i = 0; i < nBase; ++i) v[i] = base->locs[fb[i]].lon;
  gnSummarize(r, v);
  const double minlon = r.min, maxlon = r.max, midlon = (minlon + maxlon) / 2.0;
  GnLoc mid;
  mid.lat = midlat;
  mid.lon = midlon;

  // midpoint -> farthest base
  bool c = false;
  std::vector<double> cont(nBase);
  for (size_t i = 0; i < nBase; ++i) {
    v[i] = dist(mid, base->locs[fb[i]], true, &c);
    cont[i] = c ? 1.0 : 0.0;
  }
  contSummary(cont);
  gnSummarize(r, v);
  const double dfar = r.max;

  // midpoint -> every neighbor; a missing ellipsoid distance counts as 0 so the
  // neighbor stays available further down
  std::vector<size_t> order = fn;
  std::vector<double> dn(order.size()), contN(order.size());
  for (size_t k = 0; k < order.size(); ++k) {
    dn[k] = dist(mid, nbor->locs[order[k]], true, &c);
    contN[k] = c ? 1.0 : 0.0;
  }
  if (!sphere) {
    contSummary(contN);
    for (double& x : dn)
      if (gnMiss(x)) x = 0.0;
  }
  double thr;
  if (nearcount > 0) {
    const long long minnbor = nearcount + (ignore ? 1 : 0);
    double dnear;
    if (minnbor == 1) {
      gnSummarize(r, dn);
      dnear = r.min;
    } else {
      // Neighbors ordered by distance from the midpoint, ties by neighbor id;
      // from here on the region keeps them in that order.
      std::vector<size_t> idx(order.size());
      for (size_t k = 0; k < idx.size(); ++k) idx[k] = k;
      std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
        if (gnLT(dn[a], dn[b])) return true;
        if (gnLT(dn[b], dn[a])) return false;
        return idBefore(order[a], order[b]);
      });
      std::vector<size_t> o2(idx.size());
      std::vector<double> d2(idx.size());
      for (size_t k = 0; k < idx.size(); ++k) {
        o2[k] = order[idx[k]];
        d2[k] = dn[idx[k]];
      }
      order.swap(o2);
      dn.swap(d2);
      dnear = static_cast<size_t>(minnbor) <= dn.size() ? dn[static_cast<size_t>(minnbor) - 1]
                                                         : kGnNaN;
    }
    thr = gnMax(2.0 * dfar + dnear, dfar + dwithin);
  } else {
    thr = dfar + dwithin;
  }
  std::vector<size_t> kept;
  for (size_t k = 0; k < order.size(); ++k)
    if (gnLE(dn[k], thr)) kept.push_back(order[k]);
  const size_t nNbor = kept.size();

  const double nb = static_cast<double>(nBase), nn = static_cast<double>(nNbor);
  bool baseCase = (nb * nn < ops) || nBase <= 10 || nNbor < 10;
  std::vector<size_t> split1, split2;
  if (!baseCase) {
    if (maxlat - minlat > std::cos(midlat) * (maxlon - minlon)) {
      for (size_t i : fb) (base->locs[i].lat < midlat ? split1 : split2).push_back(i);
    } else {
      for (size_t i : fb) (base->locs[i].lon < midlon ? split1 : split2).push_back(i);
      // every base on one meridian: halve by position instead
      if (split1.empty())
        for (size_t k = 0; k < nBase; ++k)
          if (static_cast<double>(k + 1) < nb / 2.0) split1.push_back(fb[k]);
      if (split2.size() == nBase) {
        split2.clear();
        for (size_t k = 0; k < nBase; ++k)
          if (static_cast<double>(k + 1) >= nb / 2.0) split2.push_back(fb[k]);
      }
    }
    // A split that leaves one side empty would search the same region again
    // forever (only possible when the midpoint rounds onto an edge): finish the
    // region here instead.
    if (split1.empty() || split2.empty()) baseCase = true;
  }
  if (!baseCase) {
    region(split2, kept);
    if (typeMismatch) return;
    region(split1, kept);
    return;
  }

  if (wide)
    baseWide(fb, kept);
  else
    baseLong(fb, kept);
  if (typeMismatch) return;
  const double runtime = elapsed();
  // the region's `timer list`: the timer has been switched on 1 + nregion times
  r.hasTimer = true;
  r.t56 = runtime;
  r.nt56 = nregion + 1.0;
  nregion += 1.0;
  ndone += nb;
  sumOps += nb * nn;
  const double timeleft = runtime / ndone * (baseN - ndone);
  if (rtime + report < runtime) {
    if (rtime == 0.0) {
      reportLines.push_back("");
      reportLines.push_back("current   base    nbor      ops in       cumul   cumul %     remaining");
      reportLines.push_back(" region   locs    locs      region     ops (M)    % done    (hh:mm:ss)");
    }
    // hh:mm:ss -- an r-class helper, so r() is now just its string
    const double hh = std::trunc(timeleft / 3600.0);
    const double m3600 = timeleft - 3600.0 * std::floor(timeleft / 3600.0);
    const double mm = std::trunc(m3600 / 60.0);
    const double m60 = timeleft - 60.0 * std::floor(timeleft / 60.0);
    const double ss = std::floor(m60 + 0.5);
    r = GnRState();
    r.kind = GnRState::Kind::Hms;
    r.hms = gnFixed(hh, 2, 0, false, false) + ":" + gnFixed(mm, 2, 0, false, false) + ":" +
            gnFixed(ss, 2, 0, false, false);
    for (char& ch : r.hms)
      if (ch == ' ') ch = '0';  // %02.0f
    std::string line = gnFixed(nregion, 6, 0, false, false) + gnFixed(nb, 8, 0, true, false) +
                       gnFixed(nn, 8, 0, true, false) + gnFixed(nb * nn, 12, 0, true, false) +
                       gnFixed(sumOps / 1e6, 12, 1, true, false) +
                       gnFixed(ndone / baseN * 100.0, 10, 1, false, false);
    std::string hmsField = r.hms;
    if (hmsField.size() < 14) hmsField.insert(0, 14 - hmsField.size(), ' ');
    reportLines.push_back(line + hmsField);
    rtime = runtime;
  }
}

// One number given to a `numlist max=1` option, checked in syntax's order.
// 0 = ok, else the return code and *msg.
int gnNumlist1(const std::string& opt, const std::string& text, bool integer, double bound,
               bool strict, double* out, std::string* msg) {
  const std::vector<std::string> toks = splitWs(text);
  std::vector<double> vals;
  for (const auto& t : toks) {
    double v = 0.0;
    if (!parseStrictDouble(t, &v)) {
      *msg = "invalid numlist";
      return 121;
    }
    vals.push_back(v);
  }
  for (double v : vals)
    if (integer && v != std::floor(v)) {
      *msg = "invalid numlist has noninteger elements";
      return 126;
    }
  for (double v : vals)
    if (strict ? !(v > bound) : !(v >= bound)) {
      *msg = "invalid numlist has elements outside of allowed range";
      return 125;
    }
  if (vals.empty()) {
    *msg = "invalid numlist has too few elements";
    return 122;
  }
  if (vals.size() > 1) {
    *msg = "invalid numlist has too many elements";
    return 123;
  }
  (void)opt;
  *out = vals[0];
  return 0;
}

ojson gnErr(int rc, const std::string& msg) {
  return ojson(eval::errorBlock("syntax_error", msg, std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

// geonear is not r-class: r() afterwards -- after a failure too -- is what the
// last r-class command inside it left. Before its first one, r() is untouched.
void gnPublishR(SessionState& session, const GnRState& r) {
  if (r.kind == GnRState::Kind::None && !r.hasTimer) return;
  eval::replaceRClass(session.eval);
  std::vector<std::string> posted;
  switch (r.kind) {
    case GnRState::Kind::Summ:
      session.eval.rValues.set("N", r.n);
      session.eval.rValues.set("sum_w", r.sumw);
      session.eval.rValues.set("sum", r.sum);
      session.eval.rValues.set("mean", r.mean);
      session.eval.rValues.set("min", r.min);
      session.eval.rValues.set("max", r.max);
      posted = {"N", "sum_w", "sum", "mean", "min", "max"};
      break;
    case GnRState::Kind::Count:
      session.eval.rValues.set("N", r.n);
      posted = {"N"};
      break;
    case GnRState::Kind::Hms:
      session.eval.rStrings.set("hhmmss", r.hms);
      posted = {"hhmmss"};
      break;
    case GnRState::Kind::None:
      break;
  }
  if (r.hasTimer) {
    session.eval.rValues.set("t56", r.t56);
    session.eval.rValues.set("nt56", r.nt56);
    posted.push_back("t56");
    posted.push_back("nt56");
  }
  eval::declareRPosted(session.eval, "geonear", posted);
}

}  // namespace

ojson runGeonear(const eval::ParsedCommand& parsed, SessionState& session) {
  const auto t0 = std::chrono::steady_clock::now();
  const std::string kCmd = "geonear";
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabGeonear.known,
                                            kVocabGeonear.unimplemented))
    return ojson(*err);
  // An option named twice -- under any two spellings -- is refused at the second one, as typed
  // (vs-stata bank: `neighbors(a b c) n(3)` and `neighbors(a b c) ne(3)` are r(198)
  // "option n() not allowed"; `nea(3)` is nearcount, a different option, and runs).
  {
    std::vector<std::string> typedNames;
    try {
      const auto asTyped = eval::tokenize(parsed.raw).opts;
      if (asTyped.size() == parsed.opts.size())
        for (const auto& kv : asTyped) typedNames.push_back(kv.first);
    } catch (const eval::TokenizerError&) {
    }
    // The syntax line's switches take no argument: `wid(50)` is r(198)
    // "option wid() not allowed", as syntax answers any switch given one.
    static const std::set<std::string> kSwitches = {"miles", "ellipsoid", "ignoreself", "wide",
                                                    "long"};
    std::set<std::string> seenKeys;
    for (size_t oi = 0; oi < parsed.opts.size(); ++oi) {
      const std::string typed = oi < typedNames.size() ? typedNames[oi] : parsed.opts[oi].first;
      const bool repeat = !seenKeys.insert(parsed.opts[oi].first).second;
      const bool switchWithArg =
          kSwitches.count(parsed.opts[oi].first) != 0 && !parsed.opts[oi].second.isBool;
      if (!repeat && !switchWithArg) continue;
      return ojson(eval::errorBlock("syntax_error",
                                    "option " + typed + (parsed.opts[oi].second.isBool ? "" : "()") +
                                        " not allowed",
                                    std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    }
  }
  if (!session.hasData()) return ojson(eval::noDataLoaded());

  // `id lat lon using FILE` -- `using` arrives as an ordinary varlist token.
  std::vector<std::string> head;
  std::string usingTyped;  // THE SPELLING THE USER TYPED (defect class 5)
  {
    bool sawUsing = false;
    for (const auto& w : parsed.varlist) {
      if (!sawUsing && lowerOf(w) == "using") {
        sawUsing = true;
        continue;
      }
      if (sawUsing) {
        if (usingTyped.empty()) usingTyped = w;
      } else {
        head.push_back(w);
      }
    }
    // geonear's syntax line requires `using`: without it, r(100) "using
    // required" (vs-stata bank 2cb4bf37dc9a530b).
    if (!sawUsing)
      return ojson(eval::errorBlock("syntax_error", "using required", std::nullopt, std::nullopt,
                                    std::nullopt, "r(100)"));
    if (usingTyped.empty() || head.size() != 3) {
      return gxSyntax(kCmd +
                      ": syntax is `geonear id lat lon using \"FILE\", neighbors(nid nlat nlon) "
                      "[nearcount(#) miles genstub(stub)]`");
    }
  }
  const std::string mId = trimOf(dequote(trimOf(head[0])));
  const std::string mLat = trimOf(dequote(trimOf(head[1])));
  const std::string mLon = trimOf(dequote(trimOf(head[2])));

  const std::optional<std::string> nbOpt = optStr(parsed.opts, "neighbors");
  if (!nbOpt.has_value() || nbOpt->empty())
    return gxSyntax(kCmd + ": neighbors(nid nlat nlon) is required — it names the id, latitude "
                           "and longitude variables in the using file.");
  const std::vector<std::string> nb = splitWs(*nbOpt);
  if (nb.size() != 3)
    return gxSyntax(kCmd + ": neighbors() takes exactly three variable names (id lat lon), got `" +
                    *nbOpt + "'.");

  GnRun run;
  run.t0 = t0;
  long long nearcount = 1;
  if (auto nc = optStr(parsed.opts, "nearcount")) {
    if (!parseStrictInt(*nc, &nearcount))
      return gnErr(198, "option nearcount() incorrectly specified");
  }
  // The syntax line's numlist options.
  double opsV = kGnNaN, withinV = kGnNaN, limitV = kGnNaN, reportV = kGnNaN;
  {
    struct NL {
      const char* name;
      bool integer;
      double bound;
      bool strict;
      double* out;
    } nls[] = {{"report", false, 0.0, false, &reportV},
               {"ops", true, 0.0, true, &opsV},
               {"within", false, 0.0, true, &withinV},
               {"limit", true, 0.0, true, &limitV}};
    for (const auto& nl : nls) {
      auto s = optStr(parsed.opts, nl.name);
      if (!s.has_value()) continue;
      std::string msg;
      const int rc = gnNumlist1(nl.name, *s, nl.integer, nl.bound, nl.strict, nl.out, &msg);
      if (rc != 0) return gnErr(rc, msg);
    }
  }
  const bool wideOpt = hasFlag(parsed.opts, "wide");
  const bool longOpt = hasFlag(parsed.opts, "long");
  const std::optional<std::string> genstubOpt = optStr(parsed.opts, "genstub");
  if (wideOpt && longOpt) return gnErr(198, "wide and long cannot be combined");
  run.wide = !longOpt;
  if (run.wide) {
    if (nearcount < 1)
      return gnErr(198, "value must be >= 1 : option nearcount(" + std::to_string(nearcount) + ")");
    if (!gnMiss(withinV) || !gnMiss(limitV)) return gnErr(198, "long form option(s) not allowed");
  } else {
    if (nearcount < 0)
      return gnErr(198, "value must be >= 0 : option nearcount(" + std::to_string(nearcount) + ")");
    if (genstubOpt.has_value())
      return gnErr(198, "genstub(" + *genstubOpt + ") not allowed in long form mode");
  }
  // limit(.) is "no limit"; a limit below nearcount() is refused.
  if (!gnMiss(limitV) && limitV < static_cast<double>(nearcount))
    return gnErr(198, "limit(" + piet::fmtStataDefaultG(limitV) + ") < nearcount(" +
                          std::to_string(nearcount) + ")");
  const bool miles = hasFlag(parsed.opts, "miles");
  run.ops = gnMiss(opsV) ? (run.wide ? 15000.0 : 7000.0) : opsV;
  run.ignore = hasFlag(parsed.opts, "ignoreself");
  run.nearcount = nearcount;
  run.limit = limitV;

  // The earth model. geonear's DEFAULT IS THE SPHERE (R = 6371 km) and the
  // ellipsoid is opted into by `ellipsoid`, a() or f() -- the opposite of
  // geodist, whose default is the ellipsoid (read out of both packages
  // 2026-09-04). a() is the semi-major axis in metres and f() the RECIPROCAL of
  // the flattening, both required together; WGS 1984 when neither is given.
  {
    const auto aOpt = optStr(parsed.opts, "a");
    const auto fOpt = optStr(parsed.opts, "f");
    const auto radOpt = optStr(parsed.opts, "radius");
    if (hasFlag(parsed.opts, "ellipsoid") || aOpt.has_value() || fOpt.has_value()) {
      if (radOpt.has_value()) return gnErr(198, "Sphere and ellipsoid model cannot be combined");
      if (aOpt.has_value() || fOpt.has_value()) {
        double av = 0.0, fv = 0.0;
        const bool aNum = aOpt.has_value() && parseStrictDouble(trimOf(*aOpt), &av);
        const bool fNum = fOpt.has_value() && parseStrictDouble(trimOf(*fOpt), &fv);
        if (!aNum || !fNum)
          return gnErr(7,
                       "reference ellipsoid parameters incorrectly specified\n"
                       "use option a() for the semi-major axis, in meters\n"
                       "use option f() for the reciprocal of flattening ratio\n"
                       "e.g. a(6378249.145) f(293.465) for Clarke 1880");
        if (av <= 0.0)
          return gnErr(198, "semi-major axis (in meters) <= 0 : option a(" + trimOf(*aOpt) + ")");
        if (fv <= 0.0)
          return gnErr(198,
                       "reciprocal of flattening ratio <= 0 : option f(" + trimOf(*fOpt) + ")");
        run.ellA = av;
        run.ellF = 1.0 / fv;
      }
      run.sphere = false;
    } else {
      run.sphere = true;
      if (radOpt.has_value()) {
        double rv = 0.0;
        if (!parseStrictDouble(trimOf(*radOpt), &rv))
          return gnErr(7, "was expecting a number: option radius(" + *radOpt + ")");
        if (rv <= 0.0) return gnErr(198, "radius must be > 0");
        run.R = rv;
      }
    }
  }
  run.dwithin = gnMiss(withinV) ? 0.0 : withinV;
  if (miles) run.dwithin = run.dwithin * kGnKmPerMile;
  run.report = gnMiss(reportV) ? 10.0 : reportV;

  // From here on a failure leaves r() where the package's last r-class command
  // left it (bank 9502e3b2b091107b, 896f4b21aaa90798: the base longitudes'
  // summary after a later failure); before the first one, r() is untouched.
  auto fail = [&](ojson err) {
    gnPublishR(session, run.r);
    return err;
  };

  // ---- master frame ------------------------------------------------------
  ReadFrame rf(session, {mId, mLat, mLon});
  Datastore* master = rf.get();
  if (master == nullptr)
    return gxError(kCmd + ": could not read the data" + (rf.why().empty() ? "" : " — " + rf.why()),
                   "data_io");
  if (!master->has(mId)) return gxError("variable " + mId + " not found");
  for (const auto& v : {mLat, mLon})
    if (!master->has(v)) return gxError("variable " + v + " not found");
  const bool mIdStr = master->dtype(mId) == "factor";
  const std::vector<std::string> mIdText =
      mIdStr ? columnAsStrings(*master, mId) : std::vector<std::string>();
  const std::vector<double> mIdNum =
      mIdStr ? std::vector<double>() : columnAsDoubles(*master, mId);
  auto readCoord = [](Datastore& ds, const std::string& v) {
    GnCoord c;
    c.str = ds.dtype(v) == "factor";
    if (c.str)
      c.text = columnAsStrings(ds, v);
    else
      c.num = columnAsDoubles(ds, v);
    return c;
  };
  const GnCoord mLatC = readCoord(*master, mLat);
  const GnCoord mLonC = readCoord(*master, mLon);
  const int64_t n = master->nRows();
  GnSide baseSide;
  {
    std::string msg;
    const int rc = gnPrepLocations("base", mId, mLat, mLon, mIdStr, mIdNum, mIdText, mLatC,
                                   mLonC, &baseSide, &run.r, &msg);
    if (rc != 0) return fail(gnErr(rc, msg));
  }

  // ---- using frame -------------------------------------------------------
  // [D] geonear's using takes the .dta a bare name stands for, as merge's does.
  const std::string usingResolved =
      dv_detail::resolveUsingDataset(session, trimOf(dequote(trimOf(usingTyped))));
  session.materializeVirtualSave(usingResolved);  // BUG-125: a save_virtual'd tempfile
  {
    std::error_code ec;
    if (!std::filesystem::exists(cecon::to_native_path(usingResolved), ec)) {
      // `use` names the file it looked for: a name without an extension is a .dta.
      std::string shown = trimOf(dequote(trimOf(usingTyped)));
      const size_t slash = shown.find_last_of("/\\");
      if (shown.find('.', slash == std::string::npos ? 0 : slash + 1) == std::string::npos)
        shown += ".dta";
      return fail(gnErr(601, "file " + shown + " not found"));
    }
  }
  std::string nbHbin = usingResolved;
  {
    std::string ext;
    const size_t slash = usingResolved.find_last_of('/');
    const std::string base =
        slash == std::string::npos ? usingResolved : usingResolved.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) ext = lowerOf(base.substr(dot));
    if (ext == ".dta") {
      const std::string conv = nextPath(session.workdir(), "gxnb_dta");
      if (auto e = runVerb({"import-dta", usingResolved, conv})) {
        return fail(gxError(kCmd + " using: cannot read '" + usingTyped + "': " +
                            e->value("message", std::string("conversion failed"))));
      }
      nbHbin = conv;
    } else if (ext == ".csv" || ext == ".tsv") {
      const std::string conv = nextPath(session.workdir(), "gxnb_csv");
      const std::string delim = (ext == ".tsv") ? "\t" : ",";
      if (auto e = runVerb({"convert", "--data", usingResolved, "--out", conv, "--delim", delim})) {
        return fail(gxError(kCmd + " using: cannot read '" + usingTyped + "': " +
                            e->value("message", std::string("conversion failed"))));
      }
      nbHbin = conv;
    }
  }

  std::unique_ptr<Datastore> nbDs;
  try {
    nbDs = std::make_unique<Datastore>(nbHbin);
  } catch (const std::exception& e) {
    return fail(gxError(kCmd + " using: could not open '" + usingTyped + "' — " + e.what(),
                        "data_io"));
  }
  // The package keeps (wide) or expands (long) the three names in the using
  // data: one that is not there is r(111) (bank 9502e3b2b091107b).
  for (const auto& v : nb) {
    if (!nbDs->has(v)) return fail(gnErr(111, "variable " + v + " not found"));
  }
  // The long form names its rows by both ids, so they must differ.
  if (!run.wide && nb[0] == mId)
    return fail(gnErr(198, "identifier variables names must not be the same"));
  const bool nbIdIsFactor = nbDs->dtype(nb[0]) == "factor";
  const std::vector<std::string> nIdText =
      nbIdIsFactor ? columnAsStrings(*nbDs, nb[0]) : std::vector<std::string>();
  const std::vector<double> nIdNum =
      nbIdIsFactor ? std::vector<double>() : columnAsDoubles(*nbDs, nb[0]);
  const GnCoord nLatC = readCoord(*nbDs, nb[1]);
  const GnCoord nLonC = readCoord(*nbDs, nb[2]);
  const int64_t m = nbDs->nRows();
  GnSide nborSide;
  {
    std::string msg;
    const int rc = gnPrepLocations("nbor", nb[0], nb[1], nb[2], nbIdIsFactor, nIdNum, nIdText,
                                   nLatC, nLonC, &nborSide, &run.r, &msg);
    if (rc != 0) return fail(gnErr(rc, msg));
  }
  const long long minnbor = nearcount + (run.ignore ? 1 : 0);
  if (static_cast<long long>(nborSide.locs.size()) < minnbor)
    return fail(
        gnErr(2001, "not enough observations to satisfy nearcount\nnumber of nbor locations = " +
                        std::to_string(nborSide.locs.size())));

  // ---- the pair cap, BEFORE any column is written ------------------------
  {
    constexpr long double kPairCap = 5e7L;
    const long double pairs = static_cast<long double>(n) * static_cast<long double>(m);
    if (pairs > kPairCap) {
      std::ostringstream oss;
      oss << kCmd << ": n×m = " << static_cast<long long>(pairs)
          << " exceeds this build's 5e7 pair cap; restrict the sample.";
      return fail(gxError(oss.str()));
    }
  }

  // ---- the generated column names ----------------------------------------
  // The package names its result variables after the search, so they are
  // checked there (and r() is the search's when one is refused).
  // BUG-418: the default stem is the LITERAL `nid`, not the neighbours' id
  // variable. geonear is `if "`genstub'" == "" local genstub nid`, and the
  // package's help documents `nid`/`km_to_nid` "unless genstub()". Taking the
  // variable name was a deliberate open decision here (the note below used to say
  // so); the 2026-09-06 oracle settled it, and taking the variable name is wrong
  // twice: `gen near = km_to_nid` written against Stata fails with "variable not
  // found", and the help's own same-name idiom `neighbors(id lat lon)` was refused
  // rc 110 because the stem collided with the master's key.
  const std::string stem = genstubOpt.value_or(std::string("nid"));
  const std::string distPrefix = miles ? "mi_to_" : "km_to_";
  const size_t k = static_cast<size_t>(nearcount);
  std::vector<std::string> idNames, distNames;
  if (run.wide) {
    for (size_t j = 1; j <= k; ++j) {
      const std::string suffix = (k == 1) ? std::string() : std::to_string(j);
      idNames.push_back(stem + suffix);
      distNames.push_back(distPrefix + stem + suffix);
    }
  }

  // ---- the region search -------------------------------------------------
  run.base = &baseSide;
  run.nbor = &nborSide;
  run.baseN = static_cast<double>(baseSide.locs.size());
  const size_t nBaseLoc = baseSide.locs.size(), nNborLoc = nborSide.locs.size();
  if (run.wide) {
    run.idc.assign(k, std::vector<long long>(nBaseLoc, -1));
    run.cd.assign(k, std::vector<double>(nBaseLoc, kGnNaN));
  }
  {
    std::vector<size_t> fb(nBaseLoc), fn(nNborLoc);
    for (size_t i = 0; i < nBaseLoc; ++i) fb[i] = i;
    for (size_t i = 0; i < nNborLoc; ++i) fn[i] = i;
    run.region(fb, fn);
  }
  // ignoreself compared a string id with a numeric one in the first region
  // that had neighbors; r() is what that region had computed by then.
  if (run.typeMismatch) return fail(gnErr(109, "type mismatch"));
  // Wide results are merged onto the master the old way, which holds the
  // master inviolate: a result variable the master already has, of the same
  // kind (numeric or string), keeps the master's values and is not written.
  // Only the base id itself collides, inside the results, before the merge.
  // A master variable of the other kind is still refused: what the old merge
  // does with it is not documented.
  std::vector<char> masterKeeps;
  if (run.wide) {
    Datastore* cur = nullptr;
    try {
      cur = session.datastore();
    } catch (const std::exception&) {
      cur = nullptr;
    }
    for (size_t j = 0; j < k; ++j)
      for (const auto* nm : {&distNames[j], &idNames[j]})
        if (cur == nullptr || !cur->has(*nm)) {
          ojson g = newVarGuard(session, kCmd, *nm);
          if (!g.is_null()) return fail(g);
        }
    for (size_t j = 0; j < k; ++j)
      if (idNames[j] == mId || distNames[j] == mId)
        return fail(gnErr(110, "variable " + mId + " already defined"));
    for (size_t j = 0; j < k; ++j)
      for (const auto& [nm, isStr] :
           {std::pair<const std::string*, bool>{&idNames[j], nbIdIsFactor},
            std::pair<const std::string*, bool>{&distNames[j], false}}) {
        const bool has = cur != nullptr && cur->has(*nm);
        if (has && (cur->dtype(*nm) == "factor") != isStr) {
          ojson g = newVarGuard(session, kCmd, *nm);
          if (!g.is_null()) return fail(g);
        }
        masterKeeps.push_back(has ? 1 : 0);
      }
  }

  auto nborIdCell = [&](size_t ni) {
    const GnLoc& L = nborSide.locs[ni];
    return nborSide.str ? L.idStr : numCell(L.idNum);
  };
  auto unitDist = [&](double d, bool unitSphere) {
    if (unitSphere && run.sphere) d = gnFin(d * run.R);
    if (miles) d = gnFin(d / kGnKmPerMile);
    return d;
  };

  ojson blocks = ojson::array();
  if (run.wide) {
    // ---- write: the results merged onto the master by base id ------------
    // A master row takes its id's result; a row whose id is missing, or whose
    // id never had a usable location, stays missing.
    std::vector<std::vector<std::string>> idCells(k), distCells(k);
    for (size_t j = 0; j < k; ++j) {
      idCells[j].reserve(static_cast<size_t>(n));
      distCells[j].reserve(static_cast<size_t>(n));
    }
    for (int64_t i = 0; i < n; ++i) {
      long long bi = -1;
      {
        GnLoc probe;
        bool miss;
        if (baseSide.str) {
          probe.idStr = mIdText[static_cast<size_t>(i)];
          miss = probe.idStr.empty();
        } else {
          probe.idNum = mIdNum[static_cast<size_t>(i)];
          miss = gnMiss(probe.idNum);
        }
        if (!miss) {
          auto it = std::lower_bound(
              baseSide.locs.begin(), baseSide.locs.end(), probe,
              [&](const GnLoc& a, const GnLoc& b) { return gnIdCmp(a, b, baseSide.str) < 0; });
          if (it != baseSide.locs.end() && gnIdCmp(*it, probe, baseSide.str) == 0)
            bi = static_cast<long long>(it - baseSide.locs.begin());
        }
      }
      for (size_t j = 0; j < k; ++j) {
        const long long ni = bi < 0 ? -1 : run.idc[j][static_cast<size_t>(bi)];
        if (ni < 0) {
          idCells[j].emplace_back();
          distCells[j].emplace_back();
          continue;
        }
        idCells[j].push_back(nborIdCell(static_cast<size_t>(ni)));
        distCells[j].push_back(numCell(unitDist(run.cd[j][static_cast<size_t>(bi)], true)));
      }
    }
    std::string cur = *session.currentHbin();
    std::string out;
    std::vector<std::string> written;
    for (size_t j = 0; j < k; ++j) {
      if (!masterKeeps[2 * j]) {
        if (auto err = appendColumn(session, cur, idNames[j], idCells[j],
                                    nbIdIsFactor ? "factor" : "f64", &out))
          return fail(*err);
        cur = out;
        written.push_back(idNames[j]);
      }
      if (!masterKeeps[2 * j + 1]) {
        if (auto err = appendColumn(session, cur, distNames[j], distCells[j], "f64", &out))
          return fail(*err);
        cur = out;
        written.push_back(distNames[j]);
      }
    }
    session.load(cur);

    // BUG-420: Stata returns the master SORTED BY BASEID. geonear
    // restores the master, sorts it by baseid and merges the results onto it, so
    // observation 1 afterwards is the lowest base id — not whatever row order the
    // caller had. runSort is the native verb's own entry point, so the sort is
    // one implementation rather than a second one.
    {
      ojson sorted = handlers::runSort({mId}, session);
      if (sorted.is_object() && sorted.value("type", std::string()) == "error")
        return fail(sorted);
    }
    blocks.push_back(mutationResult(session, "gen", written));
  } else {
    // ---- the long form replaces the data ---------------------------------
    // No region had a neighbor left to pair: the package's result has no base
    // id or distance column, and its closing sort names one.
    if (!run.longHasPairVars)
      return fail(gnErr(111, "variable " + std::string(miles ? "d" : "idb") + " not found"));
    if (!strutil::isValidStataIdentifier(distPrefix + nb[0]))
      return fail(gnErr(198, distPrefix + nb[0] + " invalid name"));
    std::stable_sort(run.pairs.begin(), run.pairs.end(),
                     [&](const GnRun::Pair& x, const GnRun::Pair& y) {
                       const int ib = gnIdCmp(baseSide.locs[x.b], baseSide.locs[y.b], baseSide.str);
                       if (ib != 0) return ib < 0;
                       if (gnLT(x.d, y.d)) return true;
                       if (gnLT(y.d, x.d)) return false;
                       return run.idBefore(x.n, y.n);
                     });
    const std::string distName = distPrefix + nb[0];
    dataset_shape_detail::CsvTable t;
    t.names = {mId, nb[0], distName};
    t.isFactor = {static_cast<char>(baseSide.str ? 1 : 0), static_cast<char>(nborSide.str ? 1 : 0),
                  0};
    t.rows.reserve(run.pairs.size());
    for (const auto& p : run.pairs) {
      const GnLoc& B = baseSide.locs[p.b];
      t.rows.push_back({baseSide.str ? B.idStr : numCell(B.idNum), nborIdCell(p.n),
                        numCell(unitDist(p.d, false))});
    }
    const VarMeta baseIdMeta =
        session.varMeta.count(mId) != 0 ? session.varMeta[mId] : VarMeta();
    const std::map<std::string, std::string> usingTypes =
        session.checkpointStataTypes(usingResolved);
    const std::vector<std::string> before = [&] {
      std::vector<std::string> v;
      try {
        if (Datastore* d = session.datastore()) v = d->names();
      } catch (const std::exception&) {
      }
      return v;
    }();
    std::string outPath;
    if (auto err = dataset_shape_detail::writeAndConvert(session, t, "geonear", &outPath))
      return fail(*err);
    session.load(outPath);
    for (const auto& nm : t.names) {
      session.implicitFloatVars.erase(nm);
      session.varMeta[nm] = VarMeta();
    }
    session.varMeta[mId] = baseIdMeta;
    if (auto it = usingTypes.find(nb[0]); it != usingTypes.end())
      session.varMeta[nb[0]].stataType = it->second;
    session.varMeta[distName].stataType = std::string("double");
    session.varMeta[distName].format = std::string("%10.0g");
    std::vector<std::string> dropped;
    for (const auto& v : before)
      if (std::find(t.names.begin(), t.names.end(), v) == t.names.end()) dropped.push_back(v);
    blocks.push_back(mutationResult(session, "geonear", t.names, dropped));
  }

  // ---- what the package prints, and what r() is left holding --------------
  const double t56 = run.elapsed();
  if (!run.reportLines.empty()) {
    ojson rep;
    rep["type"] = "display";
    rep["text"] = joinWith(run.reportLines, "\n");
    blocks.push_back(rep);
  }
  {
    const std::string rule(79, '-');
    std::vector<std::string> lines;
    lines.push_back("");
    lines.push_back(rule);
    std::string l = "Unique base locations   = " +
                    gnFixed(static_cast<double>(nBaseLoc), 10, 0, true, true);
    gnCol(l, 42);
    l += "Unique neighbor locations = " +
         gnFixed(static_cast<double>(nNborLoc), 10, 0, true, true);
    lines.push_back(l);
    const double bxn = static_cast<double>(nBaseLoc) * static_cast<double>(nNborLoc);
    l = "Bases * Neighbors  " + (bxn > 1e6 ? "(M)  = " + gnFixed(bxn / 1e6, 12, 1, true, true)
                                           : "     = " + gnFixed(bxn, 12, 0, true, true));
    gnCol(l, 42);
    l += "Number of regions         = " + gnFixed(run.nregion, 10, 0, true, true);
    lines.push_back(l);
    l = "Computed distances " +
        (run.sumOps > 1e6 ? "(M)  = " + gnFixed(run.sumOps / 1e6, 12, 2, true, true)
                          : "     = " + gnFixed(run.sumOps, 12, 0, true, true));
    gnCol(l, 42);
    l += "Total run time (seconds)  = " + piet::fmtStataDefaultG(t56);
    lines.push_back(l);
    lines.push_back(rule);
    for (auto& s : lines)
      while (!s.empty() && s.back() == ' ') s.pop_back();
    ojson foot;
    foot["type"] = "display";
    foot["text"] = joinWith(lines, "\n");
    blocks.push_back(foot);
  }

  // The run timer is listed last, and `timer list` adds to r() rather than
  // replacing it: t56 is the elapsed seconds, nt56 the times the timer was
  // switched on (once at the start, once more after each region).
  run.r.hasTimer = true;
  run.r.t56 = t56;
  run.r.nt56 = run.nregion + 1.0;
  gnPublishR(session, run.r);
  return blocks;
}

}  // namespace piet::handlers
