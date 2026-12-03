// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// The stored results of ivprobit / ivtobit (ivml_results.cpp).
#pragma once

#include <string>

#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"

namespace piet::handlers::ivml_detail {

// What the handler knows about the fit beyond the engine's reply.
struct IvMlPostSpec {
  std::string cmd;          // "ivprobit" or "ivtobit"
  std::string vce;          // "" (oim), "robust" or "cluster"
  bool twostep = false;     // ivprobit's / ivtobit's two-step estimator
  bool llGiven = false;     // ivtobit: ll() / ll was given
  bool ulGiven = false;     // ivtobit: ul() / ul was given
  bool iterate = false;     // iterate(#) was given: a stopped fit is rc 0
  bool first = false;       // first: the table shows every equation
};

// Posts e() beyond e(b)/e(V) and lays r(table) out on `block` and the session's
// last estimation block. `raw` is the engine reply of the fit (--emit-v).
void postIvMlResults(SessionState& session, nlohmann::ordered_json& block,
                     const nlohmann::ordered_json& raw, const IvMlPostSpec& spec);

}  // namespace piet::handlers::ivml_detail
