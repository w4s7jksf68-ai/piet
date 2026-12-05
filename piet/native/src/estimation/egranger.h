// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#pragma once

#include "vendor/nlohmann/json.hpp"

namespace piet {
class SessionState;
namespace eval { struct ParsedCommand; }
namespace handlers {

// Engle-Granger residual test or two-step ECM. Returns an array of blocks.
nlohmann::ordered_json runEgranger(const eval::ParsedCommand& parsed, SessionState& session);

}  // namespace handlers
}  // namespace piet
