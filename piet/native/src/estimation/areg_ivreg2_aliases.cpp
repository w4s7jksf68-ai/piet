// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// areg, ivreg2 and xtivreg2: option normalisation, then the existing estimators.
//
//   E1  aliases onto estimators PIET already has. `areg` IS regress with an
//       absorb(); `ivreg2`/`xtivreg2` are ivregress under community spellings.
//       These normalise options and delegate -- no new mathematics.

#include "piet/handlers/estimation.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/distributions.h"  // betai / betaitail / z_critical (shared with cobra)
#include "core/exact_sum.h"  // ExactSum: summarize's accumulation (centile's mean)
#include "piet/eval/exprfns.h"  // kStataMissingSentinel
#include "piet/cobra_runner.h"
#include "piet/column_fetch.h"
#include "piet/display_hardening.h"
#include "piet/eval/errors.h"
#include "piet/inrange_filter.h"
#include "piet/mutation_result.h"
#include "piet/scratch_seq.h"
#include "io/win_compat.h"
#include "piet/loops.h"
#include "piet/session_state.h"
#include "piet/strutil.h"
#include "piet/twoway_opts.h"
#include "estimation_internal.h"
#include "estimators/postest_names.h"  // factor_vars_of / parse_level_ref (the engine's one resolver)
#include "dispatch/registry.h"  // resolveCanonical: the command word as Stata names it
#include "statistics_command_support.h"
#include "extended_estimation_internal.h"  // parseIvParenM4
#include "estimation_families_internal.h"  // inRangeConditionM4
#include "ivreg2_native.h"
#include "ivreghdfe_native.h"     // ivreghdfe's bookkeeping over ivreg2's fit
#include "ivreghdfe_residuals.h"  // its residuals() saved from that fit
#include "ivreghdfe_absorb.h"     // its absorb() terms, reghdfe's options, dof bookkeeping
#include "piet/handlers/observations.h"  // runDrop
#include "estimator_command_support.h"  // installEsampleMask: the held e(sample) put back
#include "piet/handlers/results.h"      // clearEResults

namespace piet::handlers {
using est_detail::IvParenResult;
using est_detail::parseIvParenM4;
using est_detail::parseIvParenSpelledM4;
using est_detail::inRangeConditionM4;

using ojson = nlohmann::ordered_json;
using namespace statcmd_detail;

// ===========================================================================
// E1 — aliases

// areg IS regress with an absorb(), so it routes to the same handler with a
// different stataCmd. Everything that makes areg areg (the e(df_a) absorbed
// degrees of freedom, the "Linear regression, absorbing indicators" header)
// belongs to runRegress's areg arm, not to a second copy of the estimator.
// areg's clustered dof (it charges an FE nested in the cluster, where reghdfe
// and xtreg,fe exempt it) is runRegress's areg arm too (BUG-568); that is what
// retired the BUG-684 stop-gap which used to refuse weighted areg + cluster here.
ojson runAreg(const eval::ParsedCommand& parsed, SessionState& session) {
  // BUG-569: areg's option abbreviations. w2b_estim.log measures `a(id)`,
  // `ab(id)`, `abs(id)` (areg_a(id) .. areg_abs(id)), `cl(id)` (areg_a_cl) and
  // `r` (areg_a_r) all at rc 0, but areg has no row in the generated minimum
  // table the dispatcher resolves abbreviations from, and runRegress only reads
  // the full names -- so each of them was refused "option `a` not allowed".
  // Canonicalized here to the names runRegress reads, at the measured floors
  // (absorb 1, cluster 2, robust 1); anything shorter stays as typed and is
  // refused by runRegress's unknown-option net.
  eval::ParsedCommand canon = parsed;
  auto isAbbrev = [](const std::string& key, const std::string& full, size_t floor) {
    return key.size() >= floor && key.size() <= full.size() &&
           full.compare(0, key.size(), key) == 0;
  };
  bool sawAbsorb = false;
  for (auto& [k, v] : canon.opts) {
    (void)v;
    if (isAbbrev(k, "absorb", 1)) {
      k = "absorb";
      sawAbsorb = true;
    } else if (isAbbrev(k, "cluster", 2)) {
      k = "cluster";
    } else if (isAbbrev(k, "robust", 1)) {
      k = "robust";
    }
  }
  // Stata: areg without absorb() is r(198), not a silent plain regression.
  if (!sawAbsorb) return aerSyntaxError("option absorb() required");

  return runRegress(canon, session, "areg");
}

// ivreg2 / xtivreg2 -> runIvRegress. The spellings differ from ivregress in
// their option vocabulary, not in their estimator, so this normalises and
// delegates.
namespace {
// ivreg2's option names with the shortest abbreviation ivreg2 accepts for each (a name
// with no abbreviation must be typed in full)
std::string ivreg2OptionNameM15(const std::string& kIn) {
  static const std::vector<std::pair<std::string, std::string>> kOpts = {
      {"noid", "noid"},         {"nocollin", "nocollin"},   {"first", "first"},
      {"ffirst", "ffirst"},     {"savefirst", "savefirst"}, {"savefprefix", "savefp"},
      {"rf", "rf"},             {"saverf", "saverf"},       {"saverfprefix", "saverfp"},
      {"sfirst", "sfirst"},     {"savesfirst", "savesfirst"}, {"savesfprefix", "savesfp"},
      {"small", "sm"},          {"noconstant", "noc"},      {"robust", "r"},
      {"cluster", "cl"},        {"kiefer", "kiefer"},       {"dkraay", "dkraay"},
      {"bw", "bw"},             {"kernel", "kernel"},       {"center", "center"},
      {"gmm", "gmm"},           {"gmm2s", "gmm2"},          {"cue", "cue"},
      {"liml", "liml"},         {"coviv", "coviv"},         {"fuller", "fuller"},
      {"kclass", "k"},          {"orthog", "orthog"},       {"endogtest", "endog"},
      {"redundant", "red"},     {"partial", "partial"},     {"fwl", "fwl"},
      {"level", "l"},           {"dofminus", "dofminus"},   {"sdofminus", "sdofminus"},
      {"fe", "fe"},             {"fd", "fd"}};
  const std::string k = strutil::lower(kIn);
  for (const auto& [full, mn] : kOpts)
    if (k == full) return full;
  for (const auto& [full, mn] : kOpts)
    if (k.size() >= mn.size() && full.compare(0, k.size(), k) == 0) return full;
  return k;
}
std::vector<std::string> ivreg2TokensM15(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  int depth = 0;
  for (char ch : s) {
    if (ch == '(') ++depth;
    if (ch == ')') --depth;
    if ((ch == ' ' || ch == '\t') && depth == 0) {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += ch;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}
ojson ivreg2RefuseM15(const std::string& msg, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", msg, std::nullopt,
                                std::nullopt, std::nullopt, "r(" + std::to_string(rc) + ")"));
}
// the kernel() names ivreg2 accepts, abbreviated or in full, and the name each reports
std::string ivreg2KernelM15(const std::string& kIn) {
  const std::string k = strutil::lower(strutil::trim(kIn));
  if (k.empty() || k == "bar" || k == "bartlett") return "Bartlett";
  if (k == "par" || k == "parzen") return "Parzen";
  if (k == "tru" || k == "truncated") return "Truncated";
  if (k == "thann" || k == "tukey-hanning") return "Tukey-Hanning";
  if (k == "thamm" || k == "tukey-hamming") return "Tukey-Hamming";
  if (k == "qua" || k == "qs" || k == "quadratic spectral" || k == "quadratic-spectral")
    return "Quadratic Spectral";
  if (k == "dan" || k == "daniell") return "Daniell";
  if (k == "ten" || k == "tent") return "Tent";
  return std::string();
}
}  // namespace

ojson runIvreg2(const eval::ParsedCommand& parsedIn, SessionState& session,
                const std::string& stataCmd) {
  eval::ParsedCommand parsed = parsedIn;
  const bool xtTyped = stataCmd == "xtivreg2" && strutil::lower(parsed.cmd) == "xtivreg2";
  const bool ivTyped = stataCmd == "ivreg2" && strutil::lower(parsed.cmd) == "ivreg2";
  // ivreghdfe typed: its own copy of ivreg2 (ivreghdfe_native.h), with absorb() read by
  // the engine's sample fit and partialled out by ivreg2's
  const bool hdfeTyped = stataCmd == "ivreghdfe" && strutil::lower(parsed.cmd) == "ivreghdfe";
  const bool native = xtTyped || ivTyped || hdfeTyped;
  // ivreg2 / xtivreg2 typed: every option is read here under ivreg2's own names; the
  // fit itself is recomputed after the engine's run (ivreg2_native.cpp), which only
  // supplies the estimation sample and the table's layout.
  Ivreg2NativeIn nin;
  nin.cmd = xtTyped ? "xtivreg2" : (hdfeTyped ? "ivreghdfe" : "ivreg2");
  bool hdfeAbsorb = false;    // ivreghdfe with absorb()
  std::string hdfeClustvar;   // ivreghdfe's e(clustvar) with three or more variables
  IvreghdfeAbsorb hdfeAb;     // its absorbed terms (ivreghdfe_absorb.h)
  IvreghdfeReghdfeOpts hdfeRh;  // the reghdfe options it hands on with absorb()
  std::optional<ojson> hdfeRhRefusal;  // the first of them reghdfe refuses
  std::vector<std::pair<std::string, eval::OptValue>> hdfeResidOpts;  // residuals() / residuals2
  IvreghdfeResidRequest hdfeResid;  // the residuals to save once ivreg2's fit is posted
  std::map<std::string, std::string> hdfeOwn;  // ivreghdfe's display and other own options read here
  if (hdfeTyped) {
    // an empty absorb() is no absorb(): ivreghdfe tests the option's text, and an empty
    // one runs ivreg2's own fit (rc 0)
    auto& o = parsed.opts;
    o.erase(std::remove_if(o.begin(), o.end(),
                           [](const auto& kv) {
                             return kv.first == "absorb" && !kv.second.isBool &&
                                    strutil::trim(kv.second.strValue).empty();
                           }),
            o.end());
    for (const auto& kv : o)
      if (kv.first == "absorb") hdfeAbsorb = true;
  }
  if (native) {
    for (auto& kv : parsed.opts) {
      const std::string typed = strutil::lower(kv.first);
      const std::string mapped = ivreg2OptionNameM15(kv.first);
      // ivreghdfe's syntax has no fe / fd (they fall into its catch-all)
      if (hdfeTyped && (mapped == "fe" || mapped == "fd")) continue;
      kv.first = mapped;
      // a numeric option typed without its argument (bank 5c952cd3 `ivreg2 ..., l`:
      // "option l incorrectly specified", r(198))
      if (kv.second.isBool && (kv.first == "level" || kv.first == "kclass" || kv.first == "fuller" ||
                               kv.first == "dkraay" || kv.first == "dofminus" ||
                               kv.first == "sdofminus"))
        return ivreg2RefuseM15("option " + typed + " incorrectly specified", 198);
    }
    // `in a/b`: an observation-number condition folded into `if`. Under a by: prefix
    // the range is the group's, not typed: e(cmdline) is the line without it (bank
    // 4b4e9ee7 `by foreign, sort: ivreg2 ...`)
    if (session.byGroupRange && parsed.inRange.has_value()) {
      static const std::regex inClause(R"(\s+in\s+\S+(\s*(?=,)|\s*$))");
      nin.cmdline = std::regex_replace(parsedIn.raw, inClause, "");
    }
    if (parsed.inRange.has_value() && !parsed.inRange->empty()) {
      std::optional<std::string> eff;
      if (auto err = inRangeConditionM4(session, parsed, eff, stataCmd)) return *err;
      parsed.ifExpr = eff;
      parsed.inRange.reset();
    }
  }
  eval::ParsedCommand p = parsed;

  bool robust = false, gmm2s = false;
  std::string cluster;
  bool fe = false, fd = false, small = false;
  std::vector<std::pair<std::string, eval::OptValue>> kept;
  for (const auto& kv : p.opts) {
    const std::string& k = kv.first;
    if (native) {
      const eval::OptValue& v = kv.second;
      // ivreghdfe's residuals() / residuals2: read below, saved from ivreg2's own fit
      if (hdfeTyped && isIvreghdfeResidKey(k)) {
        hdfeResidOpts.push_back(kv);
        continue;
      }
      // with absorb(), an option ivreghdfe's syntax does not name goes to reghdfe, which
      // checks it (its refusal comes after ivreg2's own option checks, below)
      if (hdfeTyped && hdfeAbsorb && isIvreghdfeReghdfeOption(k)) {
        if (auto e = readIvreghdfeReghdfeOption(k, v, hdfeRh); e && !hdfeRhRefusal) hdfeRhRefusal = e;
        continue;
      }
      // ivreghdfe's own display options and the ivreg2 options checked below (after the
      // other option checks, in the order ivreg2 reports their errors)
      if (hdfeTyped) {
        static const std::set<std::string> kOwn = {
            "noheader", "nofooter", "nooutput", "title",   "subtitle",     "depname",  "eform",
            "plus",     "noomitted", "omitted", "vsquish", "noemptycells", "baselevels",
            "allbaselevels", "bvclean", "tvar", "ivar", "sw", "psd0", "psda", "useqr",
            "nopartialsmall", "fvall", "fvsep", "b0", "smatrix", "wmatrix"};
        static const std::set<std::string> kValued = {"title", "subtitle", "depname", "eform", "tvar",
                                                      "ivar",  "b0",       "smatrix", "wmatrix"};
        const std::string full = ivreghdfeOwnOptionName(k);
        if (kOwn.count(full)) {
          if (kValued.count(full) != 0 && v.isBool)
            return ivreg2RefuseM15("option " + full + "() incorrectly specified", 198);
          if (kValued.count(full) == 0 && !v.isBool)
            return ivreg2RefuseM15("option " + full + "() not allowed", 198);
          hdfeOwn[full] = v.isBool ? std::string() : strutil::trim(v.strValue);
          continue;
        }
      }
      const std::string arg = v.isBool ? std::string() : strutil::trim(v.strValue);
      auto numArg = [&](double& out) -> bool {
        char* end = nullptr;
        out = std::strtod(arg.c_str(), &end);
        return !arg.empty() && end != nullptr && *end == '\0';
      };
      auto bare = [&]() -> std::optional<ojson> {
        if (!v.isBool) return ivreg2RefuseM15("option " + k + "() not allowed", 198);
        return std::nullopt;
      };
      // ivreghdfe's vce(): cluster varlist, robust or unadjusted, spelled in full
      if (hdfeTyped && k == "vce") {
        bool otherCluster = false, otherRobust = false;
        for (const auto& o : p.opts) {
          const std::string ok = ivreg2OptionNameM15(o.first);
          otherCluster = otherCluster ||
                         (ok == "cluster" && !o.second.isBool && !strutil::trim(o.second.strValue).empty());
          otherRobust = otherRobust || ok == "robust";
        }
        if (otherCluster) return ivreg2RefuseM15("only one of cluster() and vce() can be specified", 198);
        if (otherRobust) return ivreg2RefuseM15("robust and vce() cannot be combined; give one of them", 198);
        const auto toks = ivreg2TokensM15(arg);
        const std::string type = toks.empty() ? std::string() : toks[0];
        if (type != "cluster" && type != "robust" && type != "unadjusted")
          return ivreg2RefuseM15("vce() takes unadjusted, robust or cluster varlist", 198);
        if (type == "cluster") {
          if (toks.size() < 2) return ivreg2RefuseM15("vce(cluster ...) requires variables", 198);
          std::string cl;
          for (size_t t = 1; t < toks.size(); ++t) cl += (cl.empty() ? "" : " ") + toks[t];
          cluster = cl;
        } else if (type == "robust") {
          if (toks.size() > 1)
            return ivreg2RefuseM15("vce(robust) does not support varnames or other options", 198);
          robust = true;
        }
        continue;
      }
      if (k == "liml" || k == "cue" || k == "coviv" || k == "kiefer" || k == "center" ||
          k == "noid" || k == "nocollin" || k == "rf" || k == "saverf" || k == "sfirst" ||
          k == "savesfirst") {
        if (auto e = bare()) return *e;
        if (k == "liml") nin.est = "liml";
        else if (k == "cue") nin.est = "cue";
        else if (k == "coviv") nin.coviv = true;
        else if (k == "kiefer") nin.kiefer = true;
        else if (k == "center") nin.center = true;
        else if (k == "noid") nin.noid = true;
        else if (k == "nocollin") nin.nocollin = true;
        else if (k == "rf") nin.rf = true;
        else if (k == "saverf") nin.saverf = true;
        else if (k == "sfirst") nin.sfirst = true;
        else if (k == "savesfirst") nin.savesfirst = true;
        continue;
      }
      if (k == "kclass" || k == "fuller" || k == "dkraay" || k == "dofminus" || k == "sdofminus") {
        double x = 0;
        if (!numArg(x)) return ivreg2RefuseM15("option " + k + "() incorrectly specified", 198);
        // dkraay(), dofminus() and sdofminus() are integer options in ivreg2's syntax: a
        // fractional value is refused as syntax refuses it (bank a52b48cf `egen ..., f(1.5)`:
        // "option f() incorrectly specified")
        if ((k == "dkraay" || k == "dofminus" || k == "sdofminus") && x != std::floor(x))
          return ivreg2RefuseM15("option " + k + "() incorrectly specified", 198);
        if (k == "kclass") nin.kclass = x;
        else if (k == "fuller") nin.fuller = x;
        else if (k == "dkraay") nin.bw = x, nin.kernel = nin.kernel.empty() ? "Bartlett" : nin.kernel,
                                  nin.dkraay = x;
        else if (k == "dofminus") nin.dofminus = x;
        else nin.sdofminus = x;
        continue;
      }
      if (k == "bw") {
        double x = 0;
        // bw(auto): the bandwidth chosen from the data (ivreg2's Newey-West 1994 rule)
        if (strutil::lower(arg) == "auto") {
          nin.bwAuto = true;
          nin.bw = -1;
          continue;
        }
        if (!numArg(x) || !(x > 0))
          return ivreg2RefuseM15("bw() needs a positive number or auto", 198);
        nin.bw = x;
        continue;
      }
      if (k == "kernel") {
        nin.kernelTyped = arg;
        continue;
      }
      if (k == "orthog" || k == "endogtest" || k == "redundant") {
        const auto toks = ivreg2TokensM15(arg);
        auto& dst = k == "orthog" ? nin.orthog : (k == "endogtest" ? nin.endogtest : nin.redundant);
        for (const auto& t : toks) dst.push_back(t);
        continue;
      }
      if (k == "saverfprefix" || k == "savesfprefix") {
        if (arg.empty() || arg.find_first_of(" \t") != std::string::npos)
          return ivreg2RefuseM15("option " + k + "() incorrectly specified", 198);
        (k == "saverfprefix" ? nin.saverfprefix : nin.savesfprefix) = arg;
        if (k == "saverfprefix") nin.saverf = true;
        else nin.savesfirst = true;
        continue;
      }
      if (k == "partial" || k == "fwl") {
        for (const auto& t : ivreg2TokensM15(arg)) {
          if (t == "_cons") nin.partialCons = true;
          else nin.partial.push_back(t);
        }
        continue;
      }
      if (k == "first") nin.first = true;
      if (k == "ffirst") nin.ffirst = true;
      if (k == "savefirst") nin.savefirst = true;
      if (k == "savefprefix") {
        nin.savefirst = true;
        nin.savefprefix = arg;
      }
      if (k == "noconstant") nin.noconstant = true;
      // ivreghdfe: the first-stage and partial() options are ivreg2's own fit's alone
      // (the engine's sample fit does not read them for ivreghdfe)
      if (hdfeTyped && (k == "first" || k == "ffirst" || k == "savefirst" || k == "savefprefix" ||
                        k == "partial" || k == "fwl"))
        continue;
    }
    if (k == "noconstant" && native) {
      eval::OptValue nv = kv.second;
      kept.emplace_back("noconstant", nv);
      continue;
    }
    // BUG-569 (review round): the value shape, as runRegress checks it. A
    // valued `r(x)` used to count as robust, and a bare `cl` or an empty
    // `cl()` set no cluster, so the fit ran iid at rc 0.
    if (k == "r" || k == "robust") {
      if (!kv.second.isBool) return aerSyntaxError("option `robust` takes no argument");
      robust = true;
    } else if (k == "cl" || k == "cluster") {
      // ivreghdfe: an empty cluster() names no variable and the fit is not clustered
      // (BUG-1243: `ivreghdfe y x1 (x2 = z1), absorb(id) cluster()` rc 0, the iid fit)
      if (hdfeTyped && !kv.second.isBool && strutil::trim(kv.second.strValue).empty()) continue;
      if (kv.second.isBool || strutil::trim(kv.second.strValue).empty()) {
        return aerSyntaxError("option `cluster` requires a variable: cluster(varname)");
      }
      cluster = kv.second.strValue;
    } else if (k == "gmm2s" || (xtTyped && k == "gmm")) {
      // xtivreg2 hands its legacy `gmm` on to ivreg2 as gmm2s (bank 9927b253 `xtivreg2
      // ..., fe gmm`: e(model) gmm2s, homoskedastic weight), so the two spellings are
      // one estimator here: with robust or cluster() it is the two-step efficient GMM,
      // not 2SLS.
      gmm2s = true;
    } else if (k == "fe" && !hdfeTyped) {
      fe = true;
    } else if (k == "fd" && xtTyped) {
      fd = true;
    } else if (k == "small") {
      small = true;
    } else {
      kept.push_back(kv);
    }
  }

  // `gmm2s` alone is not GMM in the sense ivregress means: without a robust or
  // clustered weight matrix the two-step estimator collapses to 2SLS, so the
  // honest translation is 2sls plus a note rather than a silent method switch.
  const bool weighted = robust || !cluster.empty();
  // the native path recomputes the estimator: the engine runs the 2SLS fit only
  const std::string method = (gmm2s && weighted && !native) ? "gmm" : "2sls";
  // xtivreg2: exactly one of fe and fd, else
  // "error - must specify either fe or fd option" and error 198
  // (w2d_uncovered_xtivreg2.log:2866 xtivreg2_nofe_ctl).
  if (xtTyped && fe == fd) {
    return ojson(eval::errorBlock("syntax_error", "error - must specify either fe or fd option",
                                  std::nullopt, std::nullopt, std::nullopt, "r(198)"));
  }
  if (native) {
    constexpr const char* kGmmWithKclass = "gmm2s and cue cannot be combined with liml, fuller() or kclass()";
    constexpr const char* kLimlWithKclass = "liml and kclass() cannot be combined; choose one estimator";
    // the option checks, in the order ivreg2 reports their errors
    if (gmm2s && nin.est != "iv")
      return ivreg2RefuseM15(nin.est == "cue" ? "gmm2s and cue cannot be combined; choose one GMM estimator"
                                              : kGmmWithKclass,
                             198);
    if (gmm2s) nin.est = "gmm2s";
    // kclass(0) is ivreg2's default value of the option, the same as not typing it: the
    // estimator stays the one the other options choose (kclass(0) alone is 2SLS,
    // `kclass(0) liml` is LIML)
    if (nin.kclass != 0) {
      if (nin.est == "liml") return ivreg2RefuseM15(kLimlWithKclass, 198);
      if (nin.est == "cue" || nin.est == "gmm2s") return ivreg2RefuseM15(kGmmWithKclass, 198);
      if (nin.kclass < 0) return ivreg2RefuseM15("kclass() may not be negative", 198);
      nin.est = "kclass";
    }
    if (nin.fuller != 0) {
      if (nin.est == "gmm2s" || nin.est == "cue") return ivreg2RefuseM15(kGmmWithKclass, 198);
      if (nin.fuller < 0) return ivreg2RefuseM15("fuller() may not be negative", 198);
      if (nin.est == "kclass") return ivreg2RefuseM15(kLimlWithKclass, 198);
      nin.est = "liml";
    }
    // kernels: dkraay(#) is bw(#) with clustering on the time variable
    if (nin.dkraay != 0 || nin.bw != 0 || !nin.kernelTyped.empty()) {
      // bw(auto) on panel data is refused before the kernel name is checked
      if (nin.bwAuto && session.panelvar.has_value())
        return ivreg2RefuseM15("Automatic bandwidth selection not available for panel data", 198);
      const std::string kn = ivreg2KernelM15(nin.kernelTyped);
      if (kn.empty()) return ivreg2RefuseM15("invalid kernel", 198);
      nin.kernel = kn;
    }
    if (nin.kiefer && nin.kernel.empty()) nin.kernel = "Truncated";
    const bool tsPanel = session.panelvar.has_value() && session.timevar.has_value();
    if (nin.dkraay != 0) {
      if (!tsPanel) return ivreg2RefuseM15("dkraay() needs panel data with a panel and a time variable set", 5);
      if (!cluster.empty() && strutil::trim(cluster) != *session.timevar)
        return ivreg2RefuseM15("dkraay() clusters on the time variable " + *session.timevar +
                                   "; leave out cluster() or name that variable in it",
                               198);
      cluster = *session.timevar;
    }
    if (nin.kiefer) {
      if (!tsPanel) return ivreg2RefuseM15("kiefer needs panel data with a panel and a time variable set", 5);
      if (robust) return ivreg2RefuseM15("kiefer cannot be combined with robust", 198);
      if (nin.kernel != "Truncated")
        return ivreg2RefuseM15("kiefer cannot be combined with kernel(" + nin.kernel + ")", 198);
      if (nin.bw != 0) return ivreg2RefuseM15("kiefer cannot be combined with bw()", 198);
    }
    if (!nin.kernel.empty() && !session.timevar.has_value())
      return ivreg2RefuseM15("time variable not set, use -tsset varname ...-", 111);
    if (!nin.kernel.empty() && nin.bw == 0 && !nin.kiefer)
      return ivreg2RefuseM15("a kernel needs bw() with a positive number or auto", 198);
    if ((nin.est == "gmm2s" || nin.est == "cue")) {
      const IvParenResult ivp = parseIvParenSpelledM4(parsed.varlist, /*exogAfterParen=*/true);
      if (!ivp.errored && ivp.instruments.empty())
        return ivreg2RefuseM15(nin.est + " needs at least one excluded instrument", 102);
    }
    nin.robust = robust;
    nin.small = small;
    for (const auto& t : ivreg2TokensM15(cluster)) nin.cluster.push_back(t);
    if (hdfeTyped) {
      // absorb() implies small and noconstant (the absorbed effects carry the constant)
      if (hdfeAbsorb) {
        nin.small = true;
        nin.noconstant = true;
      }
      // residuals(name) / residuals2: acted on with absorb() only. They are checked
      // with the other options, before anything is fitted: a named variable must be new
      // (r(110)), and residuals2 drops an existing _reghdfe_resid there. Nothing is
      // written until ivreg2's fit has been posted, so a refused fit leaves no residuals.
      IvreghdfeResidRequest residReq;
      if (auto bad = parseIvreghdfeResidOption(hdfeResidOpts, residReq)) return *bad;
      if (!hdfeAbsorb) residReq = IvreghdfeResidRequest();
      if (hdfeAbsorb) {
        // reghdfe's own option checks, then its reading of absorb()
        if (hdfeRhRefusal) return *hdfeRhRefusal;
        std::string absRaw;
        for (const auto& o : p.opts)
          if (o.first == "absorb" && !o.second.isBool) absRaw = o.second.strValue;
        if (auto bad = parseIvreghdfeAbsorb(session, absRaw, hdfeAb)) return *bad;
        // the fits group on the terms' columns (`a#b` for an interaction)
        for (auto& o : kept)
          if (o.first == "absorb") o.second.strValue = ivreghdfeAbsorbColumns(hdfeAb);
        if (!residReq.name.empty()) {
          const IvParenResult ivt = parseIvParenSpelledM4(parsed.varlist, /*exogAfterParen=*/true);
          std::vector<std::string> terms = {ivt.y};
          for (const auto* l : {&ivt.endog, &ivt.exog}) terms.insert(terms.end(), l->begin(), l->end());
          std::vector<std::string> ivars;
          for (const auto& t : hdfeAb.terms) ivars.insert(ivars.end(), t.ivars.begin(), t.ivars.end());
          if (auto bad = checkIvreghdfeResidRequest(session, residReq, terms, ivars)) return *bad;
        }
        // reghdfe drops what an earlier fit saved (__hdfe*), and residuals2 the old
        // _reghdfe_resid, as they start
        dropIvreghdfeSavedEstimates(session);
        if (residReq.replace) {
          Datastore* ds0 = session.datastore();
          if (ds0 != nullptr && ds0->has(residReq.name)) {
            const ojson d = runDrop({residReq.name}, session);
            if (d.is_object() && d.value("type", std::string()) == "error") return d;
          }
        }
      }
      hdfeResid = residReq;
      // the checks of the options read into hdfeOwn, in the order ivreg2 reports their errors
      auto own = [&hdfeOwn](const char* n) { return hdfeOwn.count(n) != 0; };
      auto ownArg = [&hdfeOwn](const char* n) {
        const auto it = hdfeOwn.find(n);
        return it == hdfeOwn.end() ? std::string() : it->second;
      };
      // a factor-variable term in the model (the options that only change how such
      // terms are expanded or drawn act on nothing without one)
      bool fvTerms = false;
      {
        static const std::regex fvOp(R"((^|[\s(=])(i|ib[0-9]*|ibn|ib\([a-z]+\)|c|o|b[0-9]*|i\([^)]*\))\.)",
                                     std::regex::icase);
        for (const auto& t : parsed.varlist)
          if (t.find('#') != std::string::npos || std::regex_search(t, fvOp)) fvTerms = true;
      }
      auto notComputedHere = [&](const std::string& what) {
        return est_detail::engineErrorBlockM4(
            "ivreghdfe: " + what + " is valid in Stata but is not computed in this version of PIET; "
            "nothing is estimated",
            "unsupported_option");
      };
      // tvar()/ivar() must name the variables the data are tsset/xtset by (Stata's
      // default for them); naming those is the default fit
      for (const char* tv : {"tvar", "ivar"}) {
        if (!own(tv)) continue;
        const std::string a = ownArg(tv);
        const auto toks = ivreg2TokensM15(a);
        Datastore* dsv = session.datastore();
        if (toks.size() > 1) return ivreg2RefuseM15("too many variables specified", 103);
        if (toks.empty() || dsv == nullptr || !dsv->has(toks[0]))
          return ivreg2RefuseM15("variable " + a + " not found", 111);
        const std::string set = std::string(tv) == "tvar" ? session.timevar.value_or(std::string())
                                                          : session.panelvar.value_or(std::string());
        if (toks[0] != set)
          return ivreg2RefuseM15(set.empty() ? std::string(tv) + "() names " + toks[0] +
                                                   ", but the data have no such variable set (tsset or xtset first)"
                                             : std::string(tv) + "() must name the variable the data are already set by (" +
                                                   set + ")",
                                 5);
      }
      if (own("sw")) {
        if (!nin.cluster.empty())
          return ivreg2RefuseM15("sw cannot be combined with cluster()", 198);
        if (!nin.kernel.empty())
          return ivreg2RefuseM15("sw cannot be combined with a kernel", 198);
        if (!session.panelvar.has_value())
          return ivreg2RefuseM15("sw needs a panel variable: xtset or tsset the data, or give ivar()", 198);
      }
      if (own("b0")) {
        if (nin.est == "gmm2s" || nin.est == "cue" || nin.est == "liml" || own("wmatrix"))
          return ivreg2RefuseM15("b0() cannot be combined with " +
                                     std::string(nin.est == "gmm2s" ? "gmm2s" : nin.est == "cue" ? "cue"
                                                                    : nin.est == "liml" ? "liml" : "") +
                                     (own("wmatrix") ? " " + ownArg("wmatrix") : std::string()),
                                 198);
        if (nin.kclass != 0) {
          char kb[32];
          std::snprintf(kb, sizeof(kb), "%g", nin.kclass);
          std::string ks = kb;
          if (ks.rfind("0.", 0) == 0) ks.erase(0, 1);  // Stata's .5
          return ivreg2RefuseM15("b0() cannot be combined with kclass(" + ks + ")", 198);
        }
      }
      if (own("psd0") && own("psda")) return ivreg2RefuseM15("psd0 and psda cannot be combined; choose one", 198);
      if (own("sw") && nin.wtype == "fweight")
        return ivreg2RefuseM15("sw cannot be used with fweights", 101);
      // what is not computed here: Stock-Watson's variance, a supplied coefficient vector,
      // S or weighting matrix, and the psd adjustments of an S that may not be positive
      // semidefinite (a kernel or two-way clustered S; any other S is, and is unchanged)
      if (own("sw")) return notComputedHere("sw (Stock-Watson heteroskedastic-robust statistics)");
      if (own("b0")) return notComputedHere("b0()");
      // a supplied S or W must name an existing matrix, else r(111)
      for (const char* mo : {"smatrix", "wmatrix"})
        if (own(mo) && session.eval.findMatrix(ownArg(mo)) == nullptr)
          return ivreg2RefuseM15(std::string(mo) + "(): no matrix named " + ownArg(mo), 111);
      if (own("smatrix")) return notComputedHere("smatrix()");
      if (own("wmatrix")) return notComputedHere("wmatrix()");
      if ((own("psd0") || own("psda")) && (!nin.kernel.empty() || nin.cluster.size() >= 2))
        return notComputedHere(std::string(own("psd0") ? "psd0" : "psda") +
                               " with a kernel or two-way clustered S");
      // factor-variable expansion and drawing: nothing to act on without such a term
      if (fvTerms)
        for (const char* o : {"fvall", "fvsep", "vsquish", "noemptycells", "baselevels", "allbaselevels"})
          if (own(o)) return notComputedHere(std::string(o) + " with factor-variable terms");
      // nopartialsmall: absorb() empties it (ivreghdfe), else partial()'s count stays out
      // of the small-sample adjustment
      if (own("nopartialsmall") && !hdfeAbsorb) nin.nopartialsmall = true;
      // three or more cluster variables: ivreghdfe clusters on the first two and
      // posts e(clustvar) with every one (BUG-1189; the rows missing any are dropped
      // by the sample fit)
      if (nin.cluster.size() > 2) {
        hdfeClustvar = strutil::trim(cluster);
        nin.cluster.resize(2);
      }
    }
    nin.xtmodel = xtTyped ? (fe ? "fe" : "fd") : std::string();
    // weights: fweight/iweight are ivreg2's own; the engine runs on their rows unweighted
    if (parsed.weightType.has_value() && parsed.weightVar.has_value() && !parsed.weightVar->empty()) {
      const std::string wt = strutil::lower(*parsed.weightType);
      nin.wexp = *parsed.weightVar;
      // e(wexp) shows the expression as typed (`[aw=1/w]`: `=1/w`), not the temporary
      // variable an expression is evaluated into
      nin.wexpText = strutil::trim(parsed.weightExp.value_or(*parsed.weightVar));
      if (wt == "aw" || wt == "aweight") nin.wtype = "aweight";
      else if (wt == "pw" || wt == "pweight") nin.wtype = "pweight";
      else if (wt == "fw" || wt == "fweight") nin.wtype = "fweight";
      else if (wt == "iw" || wt == "iweight") nin.wtype = "iweight";
      if (nin.wtype == "fweight" && !nin.kernel.empty())
        return ivreg2RefuseM15("fweights cannot be used with a kernel", 101);
      if (nin.wtype == "iweight" && (robust || !cluster.empty() || nin.est == "gmm2s" || !nin.kernel.empty()))
        return ivreg2RefuseM15("iweights cannot be used with robust, cluster(), gmm2s or a kernel", 101);
      // savefirst's stored first-stage estimates come from the engine's fit, which runs
      // unweighted under fweight/iweight: ivreg2's own fit stores them again from its
      // weighted first stages (ivreg2_native.cpp); xtivreg2's panel re-store is not
      // built that way, so it is refused rather than stored with the wrong numbers
      if ((nin.wtype == "fweight" || nin.wtype == "iweight") && nin.savefirst && xtTyped)
        return est_detail::engineErrorBlockM4(
            nin.cmd + ": savefirst with " + nin.wtype +
                "s is not implemented in this version of PIET (the stored first-stage estimates would "
                "not be weighted); nothing is estimated",
            "unsupported_option");
      if (nin.wtype == "fweight" || nin.wtype == "iweight") {
        const std::string cond = "!missing(" + nin.wexp + ")" +
                                 (nin.wtype == "fweight" ? " & " + nin.wexp + " != 0" : std::string());
        p.ifExpr = p.ifExpr.has_value() ? "(" + *p.ifExpr + ") & " + cond : cond;
        p.weightType.reset();
        p.weightVar.reset();
        p.weightExp.reset();
      }
    }
  }
  // A word's operator parentheses (`L(0/1).x`, `L.(x z)`, `c.a#c.(b)`) are spelled
  // out here, as ivreg2 expands them; the shared engine path below takes
  // plain words only.
  {
    const IvParenResult strict = parseIvParenM4(p.varlist, /*exogAfterParen=*/true);
    const IvParenResult sp = parseIvParenSpelledM4(p.varlist, /*exogAfterParen=*/true);
    if (strict.errored && !sp.errored) {
      std::vector<std::string> vl = {sp.y};
      vl.insert(vl.end(), sp.exog.begin(), sp.exog.end());
      std::string blk = "(";
      for (const auto& x : sp.endog) blk += (blk.size() > 1 ? " " : "") + x;
      blk += " =";
      for (const auto& x : sp.instruments) blk += " " + x;
      vl.push_back(blk + ")");
      p.varlist = vl;
    }
  }
  // xtivreg2, fd: ivreg2 on the first differences of every variable, with a constant
  if (xtTyped && fd) {
    if (!session.panelvar.has_value() || !session.timevar.has_value())
      return ivreg2RefuseM15("must specify panelvar and timevar; use xtset", 459);
    IvParenResult ivp = parseIvParenSpelledM4(parsed.varlist, /*exogAfterParen=*/true);
    if (ivp.errored) return ivreg2RefuseM15(ivp.errorMsg, 198);
    auto dv = [](std::vector<std::string> v) {
      for (auto& x : v) x = "D." + x;
      return v;
    };
    std::vector<std::string> vl = {"D." + ivp.y};
    for (const auto& x : dv(ivp.exog)) vl.push_back(x);
    std::string paren = "(";
    for (const auto& x : dv(ivp.endog)) paren += (paren.size() > 1 ? " " : "") + x;
    paren += " =";
    for (const auto& x : dv(ivp.instruments)) paren += " " + x;
    paren += ")";
    vl.push_back(paren);
    p.varlist = vl;
    nin.orthog = dv(nin.orthog);
    nin.endogtest = dv(nin.endogtest);
    nin.redundant = dv(nin.redundant);
    nin.partial = dv(nin.partial);
  }

  // B4 P0-C: `eval::OptValue{}` here was a WRONG NUMBER, not a style nit. A
  // default-constructed OptValue has isBool == false (tokenizer.h:33), and the
  // only reader of this key — vcovFromOpts (estimation_support.cpp) — matches
  // `k == "robust" && v.isBool && v.boolValue`. So the flag this loop had just
  // parsed was re-emitted in a shape its consumer could not see, `--vcov hc1`
  // was never appended, and `ivreg2 ..., robust` returned the IID standard
  // error while the census certified the option as supported. Measured on
  // auto.csv: se[mpg] 65.3314331 for bare AND robust AND small; StataBE gives
  // 65.33143 / 70.08472 / 66.23260 (oracle_p.log:250, :297, :341).
  // the native path's kernel variances and xtivreg2's two-way clustering are computed
  // after the engine's fit, which then runs robust on the rows with every cluster
  // variable present
  const bool engineSkipsCluster =
      native && !cluster.empty() && (!nin.kernel.empty() || (xtTyped && nin.cluster.size() == 2));
  if (engineSkipsCluster) {
    std::string cond;
    for (const auto& c : nin.cluster) cond += (cond.empty() ? "" : " & ") + std::string("!missing(") + c + ")";
    p.ifExpr = p.ifExpr.has_value() ? "(" + *p.ifExpr + ") & " + cond : cond;
    robust = true;
  }
  if (robust) kept.emplace_back("robust", eval::OptValue::ofBool(true));
  if (!cluster.empty() && !engineSkipsCluster) {
    eval::OptValue cv;
    cv.strValue = cluster;
    kept.emplace_back("cluster", cv);
  }
  if (fe) {
    if (!session.panelvar.has_value()) {
      return aerError(stataCmd + ": option fe requires a panel setting -- run xtset first",
                      "syntax_error");
    }
    eval::OptValue av;
    av.strValue = *session.panelvar;
    kept.emplace_back("absorb", av);
    // xtivreg2, fe: e(sample) keeps the observations of singleton panels, which the fit
    // itself does not use (bank 1ca50d92 `by breathcode, sort: xtivreg2 ..., fe`:
    // "1 observation(s) not used", e(N) 154, e(sample) 155); the native fit drops them
    if (xtTyped) kept.emplace_back("keepsingletons", eval::OptValue::ofBool(true));
  }
  p.opts = kept;

  // ivreg2's default inference is large-sample (z); `small` asks for the
  // t/F small-sample correction. ivregress's absorb path forces --small
  // unconditionally, which is right for `ivreghdfe` and wrong here, so the
  // flag is threaded (see the forceSmall argument below) rather than inherited.
  // B4 P0-C, the OTHER half — and it is not the same defect as `robust` above.
  // This line used to read `(void)small;` at the bottom of the function: the
  // flag was parsed, kept out of `kept` so it could not be rejected, and then
  // explicitly DISCARDED. The comment above it claimed "the flag is threaded
  // rather than inherited", which described a wiring that did not exist —
  // `--small` reached cobra only through `allowAbsorb`, i.e. only for
  // `ivreg2 ..., fe`. So `ivreg2 ..., small` certified an option it dropped.
  // Threading it is what the comment already said should happen.
  // `smallDefault=fe` reproduces exactly what `allowAbsorb` used to imply here: ivreg2 reports
  // the small-sample correction when it is absorbing, and not otherwise. It is spelled out now
  // because the two meanings were one bit until 2026-09-09 (BUG-474's split).
  // xtivreg2 calls ivreg2 on the within-transformed data with dofminus(N_g) and no
  // `small` of its own (xtivreg2): large-sample z statistics unless
  // `small` is typed (w2d_uncovered_xtivreg2.log:2647 `z`), so its default is not
  // the absorbing ivreg2 spelling's.
  // A string variable among the included or excluded instruments: ivreg2 runs (its
  // collinearity sweep drops it and every term swept with it, bank 45f5a010 `ivreg2
  // price make (mpg = length turn)`), on the rows where the string is not empty. The
  // engine's fit, which only supplies the sample here, runs without it; the native
  // fit reads the lists as typed.
  const std::vector<std::string> varlistTyped = p.varlist;
  if (native) {
    Datastore* ds = session.datastore();
    auto isStr = [&](const std::string& v) {
      try {
        return ds != nullptr && ds->has(v) && ds->dtype(v) == "factor";
      } catch (const std::exception&) {
        return false;
      }
    };
    std::vector<std::string> strs, vl;
    for (size_t t = 0; t < p.varlist.size(); ++t) {
      const std::string& tok = p.varlist[t];
      if (t > 0 && !tok.empty() && tok[0] != '(' && isStr(tok)) {
        strs.push_back(tok);
        continue;
      }
      if (!tok.empty() && tok[0] == '(' && tok.back() == ')' && tok.find('=') != std::string::npos) {
        const size_t eq = tok.find('=');
        std::string kept2 = tok.substr(0, eq + 1);
        for (const auto& w : ivreg2TokensM15(tok.substr(eq + 1, tok.size() - eq - 2))) {
          if (isStr(w)) strs.push_back(w);
          else kept2 += " " + w;
        }
        vl.push_back(kept2 + ")");
        continue;
      }
      vl.push_back(tok);
    }
    if (!strs.empty()) {
      p.varlist = vl;
      std::string cond;
      for (const auto& s : strs) cond += (cond.empty() ? "" : " & ") + s + " != \"\"";
      p.ifExpr = p.ifExpr.has_value() ? "(" + *p.ifExpr + ") & " + cond : cond;
    }
  }
  // The estimation results active before this command: when ivreg2's own fit refuses
  // after the engine's sample fit has run, they are put back (a refused command leaves
  // e() and e(sample) as they were), so the engine's 2SLS is never left behind
  // under ivreg2's name.
  const std::optional<LastModel> heldLm = session.lastModel();
  const auto heldSc = session.eval.eScalars;
  const auto heldSt = session.eval.eStrings;
  const auto heldMx = session.eval.eMatrices;
  const auto heldOnFit = session.eOnFitNames;
  const auto heldBlock = session.lastEstBlock;
  std::optional<std::vector<char>> heldMask;
  if (native && heldLm.has_value()) {
    if (auto rows = est_detail::esampleRowsM4(session, *heldLm); rows.has_value() && session.datastore()) {
      std::vector<char> mk(static_cast<size_t>(session.datastore()->nRows()), 0);
      for (int64_t r : *rows) mk[static_cast<size_t>(r)] = 1;
      heldMask = std::move(mk);
    }
  }
  auto restoreHeld = [&]() {
    if (!heldLm.has_value()) {
      clearEResults(session);
      return;
    }
    LastModel m = *heldLm;
    if (heldMask.has_value()) (void)e3::installEsampleMask(session, m, *heldMask);
    session.setLastModel(m);
    session.eval.eScalars = heldSc;
    session.eval.eStrings = heldSt;
    session.eval.eMatrices = heldMx;
    session.eOnFitNames = heldOnFit;
    session.lastEstBlock = heldBlock;
  };
  // ivreghdfe reads absorb() itself; its small-sample default comes with absorb()
  const bool engineAbsorb = fe || hdfeTyped;
  const bool engineSmall = (fe && !xtTyped) || hdfeTyped;
  ojson out = runIvRegress(method, p, /*allowAbsorb=*/engineAbsorb, stataCmd, session,
                           /*smallDefault=*/engineSmall, /*forceSmall=*/small);
  // The engine's fit stands only for the sample here (ivreg2's own fit recomputes every
  // result): when a duplicated or collinear term stops it ("W'W not positive-definite")
  // before ivreg2's duplicate and collinearity sweep can run, the sample is taken from a
  // fit of the dependent variable on the first endogenous regressor and the first
  // excluded instrument (or the first regressor), every other term's own missing values
  // excluded by the if condition. ivreg2's sweep then drops what is duplicated or
  // collinear, with its warnings (Stata: `ivreg2 price weight weight (mpg = length)`).
  // A duplicated endogenous regressor stops it at the second stage instead ("Xhat'Xhat
  // not positive-definite": `ivreg2 price weight (mpg mpg = length turn)`), or at the
  // count of instruments before the duplicate is dropped (`(mpg mpg = length)`): ivreg2
  // drops duplicates first and checks identification after (r(481) from its own sweep).
  const std::string outMsg = out.is_object() ? out.value("message", std::string()) : std::string();
  bool sampleRetried = false;  // the sample came from a reduced fit (below)
  if (native && out.is_object() && out.value("type", std::string()) == "error" &&
      (outMsg.find("W'W not positive-definite") != std::string::npos ||
       outMsg.find("Xhat'Xhat not positive-definite") != std::string::npos ||
       outMsg.find("under-identified: fewer instruments than endogenous regressors") != std::string::npos)) {
    const IvParenResult ivp = parseIvParenSpelledM4(p.varlist, /*exogAfterParen=*/true);
    // a sample fit of `core`, every term of `rest` required present
    auto trySample = [&](const std::vector<std::string>& core, const std::vector<std::string>& rest) {
      eval::ParsedCommand p2 = p;
      p2.varlist = core;
      if (p2.varlist.empty() || p2.varlist == p.varlist) return false;
      // a term's variables (a factor operator removed, time-series operators kept)
      static const std::regex fvop(R"(^(i|ib[0-9]+|ibn|ib\([a-z]+\)|i[0-9]+|c|o|i\([0-9 /]+\))\.)",
                                   std::regex::icase);
      std::string cond;
      for (const auto& t : rest)
        for (const auto& atom : est_detail::splitTokensM4(std::regex_replace(t, std::regex("#+"), " "))) {
          const std::string v = std::regex_replace(atom, fvop, "");
          if (!v.empty()) cond += (cond.empty() ? "" : " & ") + std::string("!missing(") + v + ")";
        }
      if (!cond.empty()) p2.ifExpr = p.ifExpr.has_value() ? "(" + *p.ifExpr + ") & " + cond : cond;
      ojson retry = runIvRegress(method, p2, /*allowAbsorb=*/engineAbsorb, stataCmd, session,
                                 /*smallDefault=*/engineSmall, /*forceSmall=*/small);
      if (retry.is_object() && retry.value("type", std::string()) != "error") {
        out = retry;
        sampleRetried = true;
        return true;
      }
      return false;
    };
    if (!ivp.errored && !ivp.endog.empty() && !ivp.instruments.empty()) {
      std::vector<std::string> rest(ivp.exog.begin(), ivp.exog.end());
      rest.insert(rest.end(), ivp.endog.begin() + 1, ivp.endog.end());
      rest.insert(rest.end(), ivp.instruments.begin() + 1, ivp.instruments.end());
      bool ok = trySample({ivp.y, "(" + ivp.endog[0], "=", ivp.instruments[0] + ")"}, rest);
      // ivreghdfe: an endogenous regressor the absorbed effects annihilate stops that fit
      // too ("Xhat'Xhat not positive-definite"; ivreg2's own fit keeps it at b = 0, bank
      // 073412864 `(x=spirits), absorb(sid)` with x = sid): the sample is then taken
      // from a fit that only reads the same rows -- the first excluded instrument as the
      // regressor, the dependent variable as its instrument -- every other term required
      // present (the absorbed singletons are the same: they depend on the rows alone)
      if (!ok && hdfeTyped) {
        std::vector<std::string> rest2(ivp.exog.begin(), ivp.exog.end());
        rest2.insert(rest2.end(), ivp.endog.begin(), ivp.endog.end());
        rest2.insert(rest2.end(), ivp.instruments.begin() + 1, ivp.instruments.end());
        (void)trySample({ivp.y, "(" + ivp.instruments[0], "=", ivp.y + ")"}, rest2);
      }
    } else if (p.varlist.size() >= 2 && p.varlist[0].find('(') == std::string::npos) {
      (void)trySample({p.varlist[0], p.varlist[1]},
                      std::vector<std::string>(p.varlist.begin() + 2, p.varlist.end()));
    }
  }
  if (native && out.is_object() && out.value("type", std::string()) != "error" &&
      session.lastModel().has_value()) {
    {
      const IvParenResult ivp = parseIvParenSpelledM4(varlistTyped, /*exogAfterParen=*/true);
      nin.depvar = ivp.y;
      nin.endog = ivp.endog;
      nin.exog = ivp.exog;
      nin.exexog = ivp.instruments;
    }
    // ivreghdfe with absorb(): the absorbed variables and their coefficient count, from
    // the engine's absorbed sample fit
    IvreghdfeFinishIn hfin;
    if (hdfeTyped && hdfeAbsorb) {
      const LastModel& elm = *session.lastModel();
      const ojson raw = elm.result && elm.result->is_object() ? *elm.result : ojson::object();
      hfin.absorb = true;
      hfin.fe = elm.fe;
      // reghdfe's bookkeeping of the absorbed terms over the estimation sample, under
      // dofadjustments(), against every listed cluster variable; groupvar()'s mobility
      // group between the first two absorbed intercepts compared
      const auto esRows = est_detail::esampleRowsM4(session, elm);
      std::vector<double> grp;
      std::string grpLabel, badVar;
      if (!esRows.has_value() ||
          !ivreghdfeDofBook(session, *esRows, hdfeAb, ivreg2TokensM15(cluster), hdfeRh.dof, hfin.dof,
                            hdfeRh.groupvar.empty() ? nullptr : &grp, &grpLabel, &badVar)) {
        restoreHeld();
        return est_detail::engineErrorBlockM4(
            "ivreghdfe: the absorbed degrees of freedom could not be computed" +
                (badVar.empty() ? std::string() : " (`" + badVar + "` cannot be read)") +
                "; no estimate is posted",
            "unsupported_option");
      }
      for (const auto& t : hdfeAb.terms) {
        hfin.absvars.push_back(t.absvar);
        hfin.extended.push_back(t.extended);
      }
      hfin.dofmethod = hdfeRh.dof;
      // reghdfe creates groupvar() while it sets up the absorbed effects, before ivreg2's
      // fit (which may still refuse)
      if (!grp.empty())
        if (auto err = saveIvreghdfeGroupvar(session, hdfeRh.groupvar, *esRows, grp, grpLabel)) {
          restoreHeld();
          return *err;
        }
      nin.absorb = hfin.fe;
      nin.absorbCt = ivreghdfeAbsorbCount(hfin.dof);
      const double nobs = raw.contains("n_obs") && raw["n_obs"].is_number() ? raw["n_obs"].get<double>() : 0.0;
      hfin.singletons = raw.contains("n_dropped_singletons") && raw["n_dropped_singletons"].is_number()
                            ? raw["n_dropped_singletons"].get<double>()
                            : 0.0;
      hfin.nFull = nobs + hfin.singletons;
      for (const auto& o : p.opts)
        if (o.first == "keepsingletons" && o.second.isBool && o.second.boolValue) hfin.keepSingletons = true;
      hfin.singletonWarning = hfin.keepSingletons && !hdfeRh.nowarn && hdfeRh.verbose > -1;
    }
    hfin.clustvar = hdfeClustvar;
    hfin.first = nin.first;
    // ivreghdfe's sample taken from a reduced fit: the model's regressor and instrument
    // lists, which r(table) and the postestimation commands read, are the command's
    // (set before ivreg2's results are posted: installing the model clears e())
    if (hdfeTyped && sampleRetried) {
      const IvParenResult ivm = parseIvParenM4(p.varlist, /*exogAfterParen=*/true);
      if (!ivm.errored) {
        LastModel m = *session.lastModel();
        m.x = ivm.endog;
        for (const auto& e : ivm.exog) m.x.push_back(e);
        m.ivEndog = ivm.endog;
        m.ivExog = ivm.exog;
        m.ivInstruments = ivm.instruments;
        session.setLastModel(m);
      }
    }
    bool posted = false;
    nin.bvclean = hdfeTyped && hdfeOwn.count("bvclean") != 0;
    if (auto err = postIvreg2Native(session, nin, out, &posted)) {
      restoreHeld();
      return *err;
    }
    if (posted && hdfeTyped) {
      // bvclean keeps omitted and base terms out of e(b)/e(V); with none in the fit it
      // changes nothing, which is the only case computed here
      if (hdfeOwn.count("bvclean")) {
        const auto ebA = session.eval.resolveEMatrixFor("b", eval::EvalSession::EReader::kCopy);
        bool marked = false;
        if (ebA.matrix.has_value())
          for (const auto& c : ebA.matrix->colnames)
            marked = marked || c.rfind("o.", 0) == 0 || c.find("b.") != std::string::npos ||
                     c.find("o.") != std::string::npos;
        if (marked) {
          restoreHeld();
          return est_detail::engineErrorBlockM4(
              "ivreghdfe: bvclean with omitted or base terms in e(b) is valid in Stata but is not "
              "computed in this version of PIET; nothing is estimated",
              "unsupported_option");
        }
      }
      // title() / subtitle() are e(title) / e(subtitle) and head the display; the
      // display options are drawn from the block (estimation-format.js formatIvreg2Block)
      if (out.is_object() && out.contains("ivreg2") && out["ivreg2"].is_object()) {
        ojson& ivb = out["ivreg2"];
        for (const char* t : {"title", "subtitle"}) {
          const auto it = hdfeOwn.find(t);
          if (it == hdfeOwn.end() || it->second.empty()) continue;
          session.eval.setEString(t, it->second);
          session.noteEOnFit(t);
          ivb[t] = it->second;
        }
        for (const char* f : {"noheader", "nofooter", "nooutput", "plus", "noomitted"})
          if (hdfeOwn.count(f)) ivb[f] = true;
        if (const auto it = hdfeOwn.find("eform"); it != hdfeOwn.end() && !it->second.empty())
          ivb["eform"] = it->second;
      }
      finishIvreghdfeNative(session, out, hfin);
      // residuals() and the absorbed term's estimates (`name=`), from the posted fit. When
      // either is refused, the command posts nothing: the results active before it are
      // put back, and residuals already written by it are dropped.
      bool residWritten = false;
      if (!hdfeResid.name.empty()) {
        IvreghdfeResidRequest rq = hdfeResid;
        rq.replace = true;
        if (auto err = saveIvreghdfeResiduals(session, rq, nin.depvar, hfin.fe, nin.wexp)) {
          restoreHeld();
          return *err;
        }
        residWritten = true;
      }
      if (hdfeAbsorb)
        if (auto err = saveIvreghdfeEstimates(session, hdfeAb, nin.depvar, nin.wexp)) {
          if (residWritten) (void)runDrop({hdfeResid.name}, session);
          restoreHeld();
          return *err;
        }
    }
    if (posted) return out;
    restoreHeld();
    // never the engine's plain 2SLS under ivreg2's name
    return est_detail::engineErrorBlockM4(nin.cmd + ": the fit could not be computed (no estimate is posted)",
                                          "unsupported_option");
  }
  if (gmm2s && !weighted && out.is_object() && out.value("type", std::string()) != "error") {
    out["notes"].push_back(
        "gmm2s without robust or cluster() is 2SLS: the two-step weight matrix "
        "equals the 2SLS one under homoskedasticity.");
  }
  // e(model) (ivreg2): gmm2s under gmm2s, with or without robust/cluster()
  // (StataBE 19.5, BUG-1223: `ivreg2 y (x = z z2), gmm2s` posts gmm2s, with _b equal to
  // 2SLS's up to rounding, and boottest then prints "GMM no longer supported"); ols when
  // there is no endogenous regressor (BUG-438); iv otherwise.
  const bool ivreg2Typed = stataCmd == "ivreg2" && strutil::lower(parsed.cmd) == "ivreg2";
  if (ivreg2Typed && out.is_object() && out.value("type", std::string()) != "error" &&
      session.lastModel().has_value()) {
    const std::string model =
        gmm2s ? "gmm2s" : (session.lastModel()->ivEndog.empty() ? "ols" : "iv");
    session.eval.setEString("model", model);
    session.noteEOnFit("model");
    // e(title) under gmm2s (bank ba4d05ae `ivreg2 ..., gmm2s`, c81bd316 with robust)
    if (gmm2s) {
      session.eval.setEString("title", "2-Step GMM estimation");
      session.noteEOnFit("title");
    }
  }
  // xtivreg2 passes gmm2s (and its legacy gmm, which it runs as gmm2s) to ivreg2: e(model)
  // gmm2s and its title (bank 6d037f0a `xtivreg2 ..., fe gmm2s`, 9927b253 `fe gmm`)
  // Reached only by the homoskedastic form (gmm2s with robust or cluster() is refused
  // as not implemented in runIvRegress), whose two-step estimate is the 2SLS one.
  if (xtTyped && out.is_object() && out.value("type", std::string()) != "error" &&
      session.lastModel().has_value()) {
    if (gmm2s) {
      session.eval.setEString("model", "gmm2s");
      session.noteEOnFit("model");
      session.eval.setEString("title", "2-Step GMM estimation");
      session.noteEOnFit("title");
    }
  }
  return out;
}

}  // namespace piet::handlers
