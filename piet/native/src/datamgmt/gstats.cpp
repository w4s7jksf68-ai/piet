// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "piet/handlers/data_values.h"
#include "piet/handlers/descriptive.h"
#include "piet/handlers/gtools_aliases.h"
#include "piet/handlers/variables.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "io/win_compat.h"  // cecon::to_native_path, cecon::native_exists
#include "piet/cobra_runner.h"
#include "piet/column_fetch.h"
#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/tokenizer.h"
#include "piet/mutation_result.h"
#include "piet/scratch_seq.h"
#include "piet/session_state.h"
#include "piet/strutil.h"
#include "gtools_internal.h"

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace gtools_detail;

// ---------------------------------------------------------------------------
// (4) gstats multiplex.
// ---------------------------------------------------------------------------

namespace {

// The sub-command as gstats resolves it: its abbreviations of tabstat and summarize, winsorize
// for winsor, residualize for hdfe; an empty word is dir.
std::string gstatsSubName(const std::string& typed) {
  const std::string w = strutil::lower(typed);
  if (w == "tab" || w == "tabs" || w == "tabst" || w == "tabsta") return "tabstat";
  if (w == "su" || w == "sum" || w == "summ" || w == "summa" || w == "summar" || w == "summari" ||
      w == "summariz")
    return "summarize";
  if (w == "winsorize") return "winsor";
  if (w == "residualize") return "hdfe";
  return w;
}

std::string gstatsSubcommand(const eval::ParsedCommand& parsed) {
  // gstats takes the line's first token as the stat, so `gstats , opts` names the stat ",".
  if (parsed.varlist.empty()) return parsed.raw.find(',') != std::string::npos ? "," : "dir";
  return gstatsSubName(parsed.varlist[0]);
}

// One option of a syntax line: its full name, the shortest spelling Stata takes (the capitals),
// and whether it is typed bare ('b') or with an argument list ('a').
struct GstatsOpt {
  const char* full;
  size_t minLen;
  char form;
};

// The options of gstats' own syntax line, then each sub-command's (gtools 1.x). Only the
// options a sub-command's handler reads are here; `noDetail`'s plain `detail` is taken too (vs-stata
// bank: `gstats sum price mpg, d` .. `detail` run as detail).
const std::vector<GstatsOpt>& gstatsOuterOpts() {
  static const std::vector<GstatsOpt> k = {
      {"by", 2, 'a'},           {"nomissing", 6, 'b'}, {"compress", 8, 'b'},
      {"forcestrl", 9, 'b'},    {"verbose", 1, 'b'},   {"benchmark", 5, 'b'},
      {"benchmarklevel", 5, 'a'}, {"hashmethod", 4, 'a'}, {"oncollision", 11, 'a'}};
  return k;
}

const std::vector<GstatsOpt>* gstatsSubOpts(const std::string& sub) {
  static const std::vector<GstatsOpt> winsor = {
      {"suffix", 1, 'a'}, {"prefix", 1, 'a'}, {"generate", 3, 'a'}, {"trim", 1, 'b'},
      {"cuts", 1, 'a'},   {"label", 1, 'b'},  {"replace", 7, 'b'},  {"noinit", 6, 'b'}};
  static const std::vector<GstatsOpt> summarize = {
      {"detail", 1, 'b'},  {"nodetail", 3, 'b'},    {"meanonly", 1, 'b'},  {"tabstat", 3, 'b'},
      {"separator", 3, 'a'}, {"columns", 3, 'a'},   {"format", 1, 'b'},    {"pooled", 4, 'b'},
      {"prettystats", 6, 'b'}, {"noprint", 7, 'b'}, {"matasave", 4, 'b'},  {"matasavename", 4, 'a'},
      {"save", 4, 'b'}};
  static const std::vector<GstatsOpt> tabstat = {
      {"detail", 1, 'b'},     {"nodetail", 3, 'b'},    {"meanonly", 1, 'b'},
      {"tabstat", 3, 'b'},    {"statistics", 1, 'a'},  {"stats", 5, 'a'},
      {"labelwidth", 6, 'a'}, {"columns", 3, 'a'},     {"formatvar", 1, 'b'},
      {"format", 1, 'a'},     {"pooled", 4, 'b'},      {"prettystats", 6, 'b'},
      {"noseparator", 5, 'b'}, {"noprint", 7, 'b'},    {"matasave", 4, 'b'},
      {"matasavename", 4, 'a'}, {"save", 4, 'b'}};
  static const std::vector<GstatsOpt> hdfe = {
      {"absorb", 6, 'a'},     {"prefix", 3, 'a'},       {"generate", 3, 'a'},
      {"replace", 7, 'b'},    {"noinit", 6, 'b'},       {"wildparse", 4, 'b'},
      {"absorbmissing", 10, 'b'}, {"algorithm", 9, 'a'}, {"method", 6, 'a'},
      {"standardize", 4, 'b'}, {"traceiter", 5, 'b'},   {"maxiter", 7, 'a'},
      {"tolerance", 3, 'a'},  {"matasave", 4, 'b'},     {"matasavename", 4, 'a'},
      {"individual", 10, 'b'}};
  static const std::vector<GstatsOpt> transform = {
      {"replace", 7, 'b'},     {"noinit", 6, 'b'},       {"nogreedy", 8, 'b'},
      {"types", 4, 'a'},       {"wildparse", 4, 'b'},    {"autorename", 4, 'b'},
      {"autorenameformat", 4, 'a'}, {"labelformat", 6, 'a'}, {"labelprogram", 6, 'a'},
      {"statprefix", 10, 'a'}, {"ties", 4, 'a'},         {"window", 6, 'a'},
      {"interval", 8, 'a'},    {"cumby", 5, 'a'},        {"shiftby", 7, 'a'},
      {"excludeself", 11, 'b'}, {"excludebounds", 13, 'b'}};
  if (sub == "winsor") return &winsor;
  if (sub == "summarize") return &summarize;
  if (sub == "tabstat") return &tabstat;
  if (sub == "hdfe") return &hdfe;
  if (sub == "transform" || sub == "moving" || sub == "range") return &transform;
  return nullptr;
}

ojson gstatsRefusal(const std::string& sub, eval::UnsupportedCommandKind kind) {
  return ojson(eval::unsupportedCommand("gstats " + sub, std::nullopt, std::nullopt,
                                         "refused:gstats_" + sub, kind));
}

}  // namespace

std::optional<std::string> gstatsOptionSpelling(const std::string& sub, const std::string& key,
                                                bool withArgs) {
  const std::vector<GstatsOpt>* own = gstatsSubOpts(gstatsSubName(sub));
  if (own == nullptr) return std::nullopt;
  const char form = withArgs ? 'a' : 'b';
  for (const auto* line : {&gstatsOuterOpts(), own})
    for (const auto& o : *line)
      if (o.form == form && key == o.full) return key;
  for (const auto* line : {&gstatsOuterOpts(), own})
    for (const auto& o : *line) {
      const std::string full(o.full);
      if (o.form == form && key.size() >= o.minLen && key.size() <= full.size() &&
          full.compare(0, key.size(), key) == 0)
        return full;
    }
  return key;
}

ojson runGstats(const eval::ParsedCommand& parsed, SessionState& session) {
  const std::string sub = gstatsSubcommand(parsed);
  // `gstats` alone is `gstats dir`: gtools reads an empty word as a member of every alias list,
  // and dir's is the first it tries (vs-stata bank ab1493854cdb2cee: the list, rc 0).
  if (sub == "dir") {
    eval::replaceRClass(session.eval);
    std::string text = "Available:";
    for (const char* s : {"winsor", "hdfe", "transform", "range", "moving", "tabstat", "summarize"})
      text += std::string("\n    gstats ") + s;
    return ojson{{"type", "display"}, {"text", text}};
  }
  const std::vector<std::string> vars =
      parsed.varlist.empty() ? std::vector<std::string>()
                             : std::vector<std::string>(parsed.varlist.begin() + 1, parsed.varlist.end());

  if (sub == "winsor") {
    // One path for every form: weights, by(), if/in and nomissing all reach the same sample.
    if (auto err = eval::rejectUnknownOptions(
            parsed.opts, {"cuts", "suffix", "prefix", "trim", "replace", "gen", "generate", "by",
                          "label", "nomissing", "noinit", "compress", "forcestrl", "hashmethod",
                          "oncollision"},
            {"verbose", "benchmark", "benchmarklevel"})) {
      return ojson(*err);
    }
    return gtWinsorRun(parsed, session, vars);
  }

  // gstats summarize, every form, with gtools' tables (gstats_compute.cpp).
  if (sub == "summarize") {
    if (auto err = eval::rejectUnknownOptions(
            parsed.opts, {"detail", "nodetail", "meanonly", "tabstat", "separator", "columns",
                          "format", "pooled", "prettystats", "noprint", "matasave",
                          "matasavename", "save", "by", "nomissing", "compress", "forcestrl",
                          "hashmethod", "oncollision"},
            {"verbose", "benchmark", "benchmarklevel"})) {
      return ojson(*err);
    }
    return gtSummarizeRun(parsed, session, vars);
  }

  // What gtools checks before it computes, in its order, for the
  // sub-commands computed nowhere in this build (vs-stata bank):
  // hdfe/residualize are beta functions and refuse without the global
  // GTOOLS_BETA (57b533398a4d6009); transform/moving/range take no gen()
  // (9bdaf3b1cd8cc98f), name their statistics from a fixed list ("Unknown
  // transformations: lag", cea723f0755175d8) and refuse a target that exists
  // without replace (fa5bd0cbc944b5f0, `(mean) price` targets price).
  auto rc198 = [](const std::string& message) {
    return ojson(eval::errorBlock("syntax_error", message, std::nullopt, std::nullopt,
                                  std::nullopt, "r(198)"));
  };
  if (sub == "hdfe") {
    const std::string beta = session.eval.globals.get("GTOOLS_BETA");
    if (beta != "I KNOW WHAT I AM DOING" && beta != "1")
      return rc198("This function is in beta; to use, you must enable beta features via\n"
                   "    global GTOOLS_BETA = \"I KNOW WHAT I AM DOING\"");
  }
  if (sub == "transform" || sub == "moving" || sub == "range") {
    for (const auto& kv : parsed.opts) {
      const std::string k = strutil::lower(kv.first);
      if (k == "gen" || k == "generate") return rc198("option gen() not allowed");
    }
    // The target-exists check reads the targets as typed; autorename and
    // wildparse name them another way, so with those it is not made here.
    bool replace = false;
    for (const auto& kv : parsed.opts) {
      const std::string k = strutil::lower(kv.first);
      auto abbrev = [&](const std::string& full, size_t minLen) {
        return k.size() >= minLen && k.size() <= full.size() && full.compare(0, k.size(), k) == 0;
      };
      if (k == "replace" || abbrev("autorename", 4) || abbrev("wildparse", 4)) replace = true;
    }
    // `(stat [args]) [target=]source ...`, the head as typed.
    std::string head;
    for (const auto& w : vars) head += (head.empty() ? "" : " ") + w;
    static const std::unordered_set<std::string> kTransforms = {
        "demean", "demedian", "normalize", "standardize", "cumsum", "moving", "range", "rank",
        "shift"};
    size_t pos = 0;
    while (pos < head.size()) {
      while (pos < head.size() && head[pos] == ' ') ++pos;
      if (pos >= head.size()) break;
      if (head[pos] == '(') {
        const size_t close = head.find(')', pos);
        if (close == std::string::npos) break;
        const std::vector<std::string> words = splitWords(head.substr(pos + 1, close - pos - 1));
        if (sub == "transform" && !words.empty() && kTransforms.count(strutil::lower(words[0])) == 0) {
          std::string listed;
          for (const auto& w : words) listed += (listed.empty() ? "" : "|") + w;
          return rc198("Unknown transformations: " + listed);
        }
        pos = close + 1;
        continue;
      }
      size_t end = head.find(' ', pos);
      if (end == std::string::npos) end = head.size();
      std::string token = head.substr(pos, end - pos);
      pos = end;
      if (token.find('=') != std::string::npos) token = token.substr(0, token.find('='));
      if (token.empty() || replace) continue;
      if (session.hasData() && session.datastore() != nullptr && session.datastore()->has(token))
        return rc198("gstats_transform: target " + token + " exists without replace");
      // `pd = price` arrives as three words: skip the `=` and the source.
      while (pos < head.size() && head[pos] == ' ') ++pos;
      if (pos < head.size() && head[pos] == '=') {
        ++pos;
        while (pos < head.size() && head[pos] == ' ') ++pos;
        while (pos < head.size() && head[pos] != ' ') ++pos;
      }
    }
  }

  if (sub == "transform" || sub == "moving" || sub == "range") {
    if (auto err = eval::rejectUnknownOptions(
            parsed.opts, {"by", "replace", "autorename", "window", "interval", "cumby", "shiftby",
                          "ties", "labelformat", "types", "nomissing", "nogreedy", "noinit",
                          "compress", "forcestrl", "hashmethod", "oncollision"},
            {"wildparse", "labelprogram", "verbose", "benchmark", "benchmarklevel"})) {
      return ojson(*err);
    }
    std::string clist;
    for (const auto& w : vars) clist += (clist.empty() ? "" : " ") + w;
    return gtTransformRun(parsed, session, sub, clist, false);
  }

  if (sub == "hdfe") {
    if (auto err = eval::rejectUnknownOptions(
            parsed.opts, {"absorb", "gen", "generate", "prefix", "replace", "by", "absorbmissing",
                          "algorithm", "method", "maxiter", "tolerance", "traceiter",
                          "standardize", "compress", "forcestrl", "hashmethod", "oncollision",
                          "nomissing", "noinit", "individual", "matasave", "matasavename"},
            {"wildparse", "verbose", "benchmark", "benchmarklevel"})) {
      return ojson(*err);
    }
    for (const auto& kv : parsed.opts)
      if (kv.first == "individual")
        return rc198("gstats_hdfe: option -individual- not implemented; values dropped row-wise");
    return gtHdfeRun(parsed, session, vars);
  }

  // gstats tabstat: tabstat's table with gtools' defaults -- statistics count sum mean sd min max,
  // statistics in columns, no Total row under by() (vs-stata bank ed43ff575dac3b9a,
  // 1b66187bb94bf186, 4933c6f2d67e98f3) -- and r() holding only the group sizes.
  if (sub == "tabstat") {
    if (auto err = eval::rejectUnknownOptions(
            parsed.opts, {"by", "statistics", "stats", "columns", "nomissing", "compress",
                          "forcestrl", "hashmethod", "oncollision", "prettystats", "labelwidth",
                          "format", "formatvar", "noseparator", "noprint", "pooled", "matasave",
                          "matasavename", "save", "nodetail", "meanonly"},
            {"verbose", "benchmark", "benchmarklevel"})) {
      return ojson(*err);
    }
    return gtTabstatRun(parsed, session, vars);
  }

  // Known gtools sub-commands with no native twin here. Named individually so
  // the reason field distinguishes them and so a later wave can find them.
  // `dir` is one (gtools' own "Unknown stat" message names it, 68c6bf52d2b84e24);
  // what it prints is not in the bank, so it keeps the not-implemented refusal.
  static const std::unordered_set<std::string> kKnownSubs = {"tab", "transform", "hdfe", "range",
                                                             "moving", "residualize", "tabstat",
                                                             "dir"};
  if (kKnownSubs.count(sub) != 0) {
    return gstatsRefusal(sub, eval::UnsupportedCommandKind::kNotImplemented);
  }
  // Not a gstats sub-command at all. kUnknownSubcommand says "the command is
  // implemented, this word is not one of its sub-commands", which is a
  // different sentence from "PIET has not built this yet" and the only one that
  // points at a typo.
  // gtools reads any other word as a statistic name it does not know.
  return ojson(eval::errorBlock("syntax_error",
                                "Unknown stat " + (parsed.varlist.empty() ? std::string(",") : parsed.varlist[0]) +
                                    ". See help gstats or gstats dir.",
                                std::nullopt, std::nullopt, std::nullopt, "r(198)"));
}

bool runGegenTransform(const eval::ParsedCommand& parsed, SessionState& session,
                       const std::string& typeToken, const std::string& name,
                       const std::string& fcnIn, const std::string& args,
                       std::vector<ojson>* blocks) {
  std::string fcn = strutil::lower(strutil::trim(fcnIn));
  for (char& c : fcn)
    if (c == '_' || c == ' ') c = '|';
  static const std::unordered_set<std::string> kTransforms = {"rank", "standardize", "normalize",
                                                              "demean", "demedian"};
  static const std::regex reShift(R"(^shift[ |]*([+-]?[0-9]+)?[ |]*$)");
  static const std::regex reCumsum(R"(^cumsum(.*)$)");
  static const std::regex reMoving(R"(^moving[ |]+([^ |]+)[ |]*([^ |]+)?[ |]*([^ |]+)?$)");
  static const std::regex reRange(
      R"(^range[ |]+([^ |]+)[ |]*([^ |]+)?[ |]*([^ |]+)?[ |]*([^ ]+)?$)");
  if (kTransforms.count(fcn) == 0 && !std::regex_match(fcn, reShift) &&
      !std::regex_match(fcn, reCumsum) && !std::regex_match(fcn, reMoving) &&
      !std::regex_match(fcn, reRange))
    return false;
  // One existing variable is the only argument these take.
  const std::vector<std::string> argWords = splitWords(args);
  Datastore* ds = session.datastore();
  if (ds == nullptr) {
    blocks->push_back(ojson(eval::noDataLoaded()));
    return true;
  }
  if (argWords.size() != 1 || !ds->has(argWords[0])) {
    blocks->push_back(ojson(eval::errorBlock("engine_error", fcn + " requires single variable input",
                                             std::nullopt, std::nullopt, std::nullopt,
                                             argWords.size() == 1 ? "r(111)" : "r(198)")));
    return true;
  }
  eval::ParsedCommand p = parsed;
  if (!typeToken.empty()) p.opts.emplace_back("types", eval::OptValue::ofString(typeToken));
  ojson made = gtTransformRun(p, session, "transform",
                              "(" + fcn + ") " + name + " = " + argWords[0], true);
  // gtools' notes (a moving statistic without a window, ...) come first, then the result.
  if (made.is_array()) {
    for (auto& b : made) blocks->push_back(std::move(b));
  } else {
    blocks->push_back(std::move(made));
  }
  return true;
}

// Called by the dispatcher after a gstats sub-command returned one block. Every computing
// sub-command publishes its own r() (winsor, transform, hdfe), and summarize and tabstat return
// arrays, which the dispatcher reads no r() from; nothing is left to publish here.
void gstatsPublishGroupResults(const eval::ParsedCommand& parsed, SessionState& session) {
  (void)parsed;
  (void)session;
}

}  // namespace piet::handlers
