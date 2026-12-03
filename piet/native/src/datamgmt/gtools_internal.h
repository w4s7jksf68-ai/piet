// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#pragma once

#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "piet/eval/errors.h"
#include "piet/eval/tokenizer.h"

namespace piet::handlers {

using ojson = nlohmann::ordered_json;

namespace gtools_detail {

// ---------------------------------------------------------------------------
// Small shared shapes.
// ---------------------------------------------------------------------------

inline ojson gtErr(const std::string& message, const std::string& code = "engine_error") {
  return ojson(eval::engineError(message, code));
}

struct ModeWord {
  std::string mode;      // "" when absent
  bool fromVarlist = false;
  size_t varlistIndex = 0;
  bool fromOpts = false;
  size_t optsIndex = 0;
  bool conflict = false;  // two DIFFERENT mode words given
};

bool parseDoubleStrict(const std::string& s, double* out);
std::vector<std::string> splitWords(const std::string& s);
ModeWord readModeWord(const eval::ParsedCommand& parsed);

// gstats_compute.cpp: the sample (if/in and the weight) and the by() groups gtools computes over.
struct GtSample {
  int64_t n = 0;
  std::vector<char> use;                     // per row: in the sample
  std::vector<double> w;                     // per row: the weight (1 unweighted)
  std::string wkind;                         // "", aw, fw, iw, pw
  std::vector<std::string> byVars;
  std::vector<std::vector<size_t>> groups;   // rows of each group, groups in key order
  std::vector<int> groupOf;                  // per row: its group, -1 outside the sample
  std::vector<std::string> groupText;        // "foreign = Domestic"
};
std::optional<ojson> gtBuildSample(SessionState& session, const eval::ParsedCommand& parsed,
                                   const std::vector<std::string>& byVars, GtSample* out);
std::optional<ojson> gtByVars(SessionState& session, const eval::ParsedCommand& parsed,
                              std::vector<std::string>* out);
void gtPublishGroupSizes(SessionState& session, const GtSample& s);
double gtStatistic(const std::string& stat, const std::vector<double>& all,
                   const std::vector<double>& w, const std::string& wkind, bool* known);
// gstats summarize and tabstat: they set r() and return their blocks as an array.
ojson gtSummarizeRun(const eval::ParsedCommand& parsed, SessionState& session,
                     const std::vector<std::string>& vars);
ojson gtTabstatRun(const eval::ParsedCommand& parsed, SessionState& session,
                   const std::vector<std::string>& vars);
ojson gtWinsorRun(const eval::ParsedCommand& parsed, SessionState& session,
                  const std::vector<std::string>& vars);
ojson gtHdfeRun(const eval::ParsedCommand& parsed, SessionState& session,
                const std::vector<std::string>& head);
// The mutation block, or an array [gtools' notes..., mutation block] when it notes a moving
// statistic without a window or a range statistic without an interval.
ojson gtTransformRun(const eval::ParsedCommand& parsed, SessionState& session,
                     const std::string& sub, const std::string& clist, bool quietGegen);

}  // namespace gtools_detail

}  // namespace piet::handlers
