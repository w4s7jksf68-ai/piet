// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
#include "prefix_support.h"
#include "text_support.h"
#include "pipeline.h"
#include "options.h"
#include "handler_declarations.h"
#include "piet/handlers/resampling.h"
#include "piet/regex_scans.h"

#include <cctype>
namespace piet::dispatch_detail {
bool interceptResampling(SessionState& session,
    ojson& blocks,
    const std::string& rawCmd) {


  // ------------------------------------------------------------------
  // 0a-bis. Resampling prefixes (P6) — intercepted BEFORE macro expansion.
  //
  // `bootstrap mean=r(mean), reps(30) seed(...): summarize y` carries an
  // expression list that must be evaluated ONCE PER REPLICATE, after that
  // replicate's inner command has posted its r()/e()/_b[]. Step 0b below would
  // substitute those references here and now — against whatever the PREVIOUS
  // command left, or erroring as unset — which is a different question from the
  // one the user asked. So the exp_list is carried verbatim into the driver;
  // the options and the inner command ARE expanded (they legitimately hold
  // locals, e.g. `reps(`R')` or `: regress `depvar' x`).
  {
    dprof::Scope __z(dprof::kResample);
    // `bs` is bootstrap's own short name (m15 S12e).
    static const std::regex reResamplePrefix(
        R"(^\s*(bootstrap|bs|jackknife|permute|rolling|statsby)\b(.*)$)", std::regex::icase);
    std::smatch rm;
    // The regex runs only on a line that starts with one of its words (every
    // dispatched command came through here; piet/regex_scans.h).
    const bool mayResample = rx::mayStartWithWordCI(rawCmd, "bootstrap") ||
                             rx::mayStartWithWordCI(rawCmd, "bs") ||
                             rx::mayStartWithWordCI(rawCmd, "jackknife") ||
                             rx::mayStartWithWordCI(rawCmd, "permute") ||
                             rx::mayStartWithWordCI(rawCmd, "rolling") ||
                             rx::mayStartWithWordCI(rawCmd, "statsby");
    if (mayResample && std::regex_match(rawCmd, rm, reResamplePrefix)) {
      const std::string typedMethod = lower(trimWs(rm.str(1)));
      const std::string method = typedMethod == "bs" ? std::string("bootstrap") : typedMethod;
      std::string rest = rm.str(2);
      // The prefix colon is the first one outside quotes AND outside brackets:
      // an exp_list element `_b[treat:lower]` (an equation-striped coefficient)
      // carries a colon of its own (lane BS; StataBE scratch-r150/lee/bs/o5.log U1).
      size_t colonPos = std::string::npos;
      {
        int depth = 0;
        const std::vector<bool> quoted = eval::quotedSpanMask(rest);  // compound quotes too
        for (size_t i = 0; i < rest.size(); ++i) {
          const char ch = rest[i];
          if (i < quoted.size() && quoted[i]) continue;
          if (ch == '(' || ch == '[' || ch == '{') ++depth;
          else if ((ch == ')' || ch == ']' || ch == '}') && depth > 0) --depth;
          else if (ch == ':' && depth == 0) {
            colonPos = i;
            break;
          }
        }
      }
      // A bare `bootstrap` / `bs` (no colon) replays the last bootstrap results;
      // with no results in memory that is r(301) "last estimates not found"
      // (vs-stata bank 08dfec863833f8f1 `bs , zzabbrprobe`). A replay of live
      // results falls through to the unsupported-command path.
      if (colonPos == std::string::npos && method == "bootstrap") {
        const std::string* ecmd = session.eval.eStrings.find("cmd");
        if (!session.eval.eLive() || ecmd == nullptr || ecmd->empty()) {
          blocks.push_back(ojson(eval::errorBlock("engine_error", "last estimates not found",
                                                  std::nullopt, std::nullopt, std::nullopt,
                                                  "r(301)")));
          return true;
        }
      }
      if (colonPos != std::string::npos) {
        std::string headPart = trimWs(rest.substr(0, colonPos));
        std::string innerRaw = trimWs(rest.substr(colonPos + 1));
        auto [expAndVar, optsOpt] = splitTopLevelComma(headPart);
        std::string expListRaw = trimWs(expAndVar);
        std::string optsRaw = optsOpt.has_value() ? trimWs(*optsOpt) : std::string();
        // `permute VAR explist` — the permutation variable sits between the
        // command word and the expression list.
        std::string permuteVar;
        if (method == "permute") {
          size_t sp = expListRaw.find_first_of(" \t");
          if (sp == std::string::npos) {
            blocks.push_back(ojson(eval::engineError(
                "permute: usage is `permute PERMVAR name=exp [...] [, options]: command`")));
            return true;
          }
          permuteVar = trimWs(expListRaw.substr(0, sp));
          expListRaw = trimWs(expListRaw.substr(sp));
        }
        // Expand the halves that MAY hold macros; the exp_list stays raw.
        auto expandHalf = [&](const std::string& in, bool* failed) -> std::string {
          if (in.empty() || !eval::hasMacroRefs(in)) return in;
          eval::ExpandResult er = eval::expandMacros(in, session.eval);
          if (er.isError) {
            blocks.push_back(er.error);
            *failed = true;
            return in;
          }
          return er.line;
        };
        bool failed = false;
        // jackknife's n(exp) is evaluated after each replicate (like the exp_list),
        // so its expression is held back from the expansion of the other options: a
        // bare `r(N)` / `e(N)` there must not become the previous command's value.
        // Only a local or global inside it is substituted (one pass).
        std::string nRaw;
        size_t nAt = std::string::npos;
        if (method == "jackknife") {
          int depth = 0;
          for (size_t i = 0; i < optsRaw.size(); ++i) {
            const char ch = optsRaw[i];
            if (ch == '(') {
              const bool word = depth == 0 && i >= 1 && (optsRaw[i - 1] == 'n' || optsRaw[i - 1] == 'N') &&
                                (i == 1 || std::isspace(static_cast<unsigned char>(optsRaw[i - 2])) ||
                                 optsRaw[i - 2] == ',');
              if (word) {
                int d = 1;
                size_t j = i + 1;
                while (j < optsRaw.size() && d > 0) {
                  if (optsRaw[j] == '(') ++d;
                  else if (optsRaw[j] == ')') --d;
                  if (d > 0) ++j;
                }
                if (j < optsRaw.size()) {
                  nRaw = optsRaw.substr(i + 1, j - i - 1);
                  nAt = i + 1;
                  optsRaw = optsRaw.substr(0, i + 1) + '\x02' + optsRaw.substr(j);
                }
                break;
              }
              ++depth;
            } else if (ch == ')' && depth > 0) {
              --depth;
            }
          }
          if (nAt != std::string::npos && nRaw.find_first_of("`$") != std::string::npos) {
            // A bare r( / e( reference beside the macros (`n(r(N)*`k'/2)`) stays as
            // written: its letter rides through the pass as a control byte.
            constexpr char kHeldR = '\x05', kHeldE = '\x06';
            std::string held = nRaw;
            for (size_t i = 0; i + 1 < held.size(); ++i) {
              if ((held[i] != 'r' && held[i] != 'e') || held[i + 1] != '(') continue;
              const char prev = i == 0 ? ' ' : held[i - 1];
              if (std::isalnum(static_cast<unsigned char>(prev)) || prev == '_' || prev == '`' || prev == '.')
                continue;
              held[i] = held[i] == 'r' ? kHeldR : kHeldE;
            }
            eval::ExpandResult er = eval::expandPass(held, session.eval);
            if (er.isError) {
              blocks.push_back(er.error);
              return true;
            }
            nRaw = eval::decodeVerbatim(er.line);
            for (char& c : nRaw) {
              if (c == kHeldR) c = 'r';
              else if (c == kHeldE) c = 'e';
            }
          }
        }
        optsRaw = expandHalf(optsRaw, &failed);
        if (failed) return true;
        if (nAt != std::string::npos) {
          const size_t ph = optsRaw.find('\x02');
          if (ph != std::string::npos) optsRaw = optsRaw.substr(0, ph) + nRaw + optsRaw.substr(ph + 1);
        }
        std::string innerCmd = expandHalf(innerRaw, &failed);
        if (failed) return true;

        ojson res = (method == "statsby")
                        ? handlers::runStatsby(expListRaw, optsRaw, innerCmd, session)
                    : (method == "rolling")
                        ? handlers::runRolling(expListRaw, optsRaw, innerCmd, session)
                        : handlers::runResample(method, permuteVar, expListRaw, optsRaw, innerCmd,
                                                session);
        if (res.is_array()) {
          for (const auto& b : res) blocks.push_back(b);
        } else {
          blocks.push_back(res);
        }
        return true;
      }
    }
  }
  return false;
}


bool interceptRandomization(SessionState& session,
    ojson& blocks,
    const std::string& rawCmd) {


  // ------------------------------------------------------------------
  // 0a-ter. `ritest` (E3, estimation/ritest_inference.cpp) -- intercepted before macro
  // expansion for the resampling prefixes' reason: its exp_list (`_b[tri]`,
  // `e(n)`) is evaluated after every replicate, never against the e() the
  // previous command left. The driver expands every other part itself.
  {
    static const std::regex reRitest(R"(^\s*ritest(\s.*)?$)", std::regex::icase);
    std::smatch rm;
    if (rx::mayStartWithWordCI(rawCmd, "ritest") && std::regex_match(rawCmd, rm, reRitest)) {
      ojson res = handlers::runRitestLine(rm[1].matched ? rm.str(1) : std::string(), session);
      for (const auto& b : res) blocks.push_back(b);
      return true;
    }
  }
  return false;
}

}
