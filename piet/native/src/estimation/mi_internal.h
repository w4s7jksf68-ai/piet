// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Multiple imputation: the shared declaration model the `mi` subcommands use.
//
// An mi dataset is an ordinary dataset plus a declaration that lives in the
// dataset's own characteristics, the way [MI] keeps it: `_dta[_mi_marker]`
// ("_mi_ds_1" when set), `_dta[_mi_style]` (wide, mlong, flong, flongsep),
// `_dta[_mi_M]` (number of imputations), `_dta[_mi_ivars]` / `_mi_pvars` /
// `_mi_rvars` (imputed, passive, regular variables), `_dta[_mi_update]` (the
// last update, seconds since 01jan1960), and per style `_dta[_mi_N]` /
// `_dta[_mi_n]` (mlong: observations in m=0 / in m>0) and `_dta[_mi_name]`
// (flongsep). Because it rides in the characteristics, the declaration survives
// save/use and preserve/restore exactly as the data do.
//
// The system variables per style:
//   wide      _mi_miss, plus _<m>_<v> for every imputed or passive v and m=1..M
//   mlong     _mi_miss _mi_m _mi_id; m=0 holds every observation, m>0 only the
//             incomplete ones; _mi_miss is missing in m>0 rows
//   flong     _mi_miss _mi_m _mi_id; every m holds every observation
//   flongsep  _mi_miss _mi_id in memory (m=0); m>0 in files _<m>_<name>.dta
//
// Every style change is done through the session's ordinary commands
// (generate, expand, sort, by, keep, drop, rename), so the frame model never
// sees anything that is not a plain dataset.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "vendor/nlohmann/json.hpp"

#include "piet/session_state.h"

namespace piet::handlers::mi {

using ojson = nlohmann::ordered_json;

struct Decl {
  std::string style;  // wide | mlong | flong | flongsep
  int M = 0;
  std::vector<std::string> ivars, pvars, rvars;
  std::string name;  // flongsep base name
  long long N = 0;   // mlong: observations in m=0
  long long n = 0;   // mlong: observations in m>0
};

// The value of `_dta[<name>]`, empty when absent.
std::string dtaChar(const SessionState& s, const std::string& name);
// The declaration, or nullopt when the data are not mi set.
std::optional<Decl> readDecl(const SessionState& s);
// Write the declaration back (every _dta[_mi_*] characteristic the style uses).
bool writeDecl(SessionState& s, const Decl& d, ojson* err);
// Remove every _dta[_mi_*] characteristic.
bool zapChars(SessionState& s, ojson* err);
// `char _dta[_mi_update]` = now.
bool stampUpdate(SessionState& s, ojson* err);
// Seconds since 01jan1960 in local time (Stata's tc() of c(current_date) c(current_time) / 1000).
double nowStataSeconds();

// An error block that carries Stata's return code.
ojson rcError(const std::string& msg, int rc);
// Run one command line through the dispatcher; its output is discarded.
bool run(SessionState& s, const std::string& line, ojson* err);
// The data must be mi set: r(119) "data not mi set" (or "no data in memory").
std::optional<ojson> assertSet(SessionState& s, Decl* out);

// Recompute _mi_miss in m=0 (1 when any imputed variable is system missing).
bool updateMiss(SessionState& s, const Decl& d, ojson* err);
// Bring the data to `to` (wide, mlong or flong) from the current style; the
// declaration is rewritten. flongsep is handled by its own routines.
bool convertStyle(SessionState& s, Decl& d, const std::string& to, ojson* err);
// Make the data "proper": complete observations carry their m=0 values of the
// imputed and passive variables in every m, _mi_miss is current, mlong keeps
// exactly the incomplete observations in m>0.
bool certifyProper(SessionState& s, Decl& d, ojson* err);

// Map an abbreviation of a style name to the style (flongsep from 6 letters,
// flong and mlong from 2, wide from 1), or "".
std::string mapStyle(const std::string& word);

// Number of observations satisfying `cond` (empty = all).
long long countIf(SessionState& s, const std::string& cond, ojson* err);

// Subcommands implemented in mi_styles.cpp (raw = the text after the subcommand word).
ojson miSet(const std::string& raw, SessionState& s);
ojson miQuery(const std::string& raw, SessionState& s);
ojson miDescribe(const std::string& raw, SessionState& s);
ojson miRegister(const std::string& raw, SessionState& s);
ojson miUnregister(const std::string& raw, SessionState& s);
ojson miUnset(const std::string& raw, SessionState& s);
ojson miUpdate(const std::string& raw, SessionState& s);
ojson miReset(const std::string& raw, SessionState& s);
ojson miConvert(const std::string& raw, SessionState& s);
ojson miExtract(const std::string& raw, SessionState& s);
ojson miMisstable(const std::string& raw, SessionState& s);
ojson miXeq(const std::string& raw, SessionState& s);
ojson miVarying(const std::string& raw, SessionState& s);
ojson miPassive(const std::string& raw, SessionState& s);
ojson miReshape(const std::string& raw, SessionState& s);
// mi_estimate.cpp
ojson miEstimate(const std::string& raw, SessionState& s);
ojson miTest(const std::string& raw, SessionState& s);

// mi impute (mi_impute_commands.cpp): the imputed values of one variable --
// the m=0 rows (0-based, m=0 order) that receive a value and, per target
// imputation, the values (NaN = leave missing).
struct ImputedVar {
  std::string name;
  std::vector<long long> rows;
  std::vector<std::vector<double>> values;
};
// Write the values into imputations `targets` (the replaced ones, then `add`
// new ones) in the data's style; float storage unless `asDouble` or the
// variable is double or long; the declaration and the update stamp follow.
bool writeImputations(SessionState& s, Decl& d, const std::vector<ImputedVar>& vars, const std::vector<int>& targets,
                      int add, bool asDouble, ojson* err);
// The accounting table block (piet/frontend table-format.js formatMiImpute).
struct ImputeTableRow {
  std::string variable;
  long long complete = 0, incomplete = 0, imputed = 0, total = 0;
};
struct ImputeHeaderLine {
  std::string left, label;
  double value = 0;
};
struct ImputeTable {
  std::string title, title2;
  int M = 0, added = 0, updated = 0;
  std::vector<int> targets;
  std::vector<ImputeHeaderLine> header2;  // the lines after the first three
  std::vector<std::string> legend;        // method legend lines above the table
  std::vector<ImputeTableRow> rows;
};
ojson imputeTableBlock(const ImputeTable& t);
// Imputation variables with no soft missing value (mi_impute_commands.cpp):
// the note, and the reply and r() when nothing is left to impute.
std::string nomissNote(const std::vector<std::string>& complete, bool othersLeft);
ojson imputeNothing(SessionState& s, const Decl& d, const std::string& method, const std::vector<std::string>& ivars,
                    const std::string& uvmethods, const std::string& rngstate, const std::string& rseed,
                    const std::string& note);
ojson runImputeUnivariate(const std::string& method, const std::string& raw, SessionState& s);
ojson runImputeChained(const std::string& raw, SessionState& s);
ojson runImputeMvn(const std::string& raw, SessionState& s);

// Split `text` at its first top-level comma: {before, after} (after without the comma).
std::pair<std::string, std::string> splitComma(const std::string& text);
// Whitespace tokens.
std::vector<std::string> words(const std::string& text);
std::string trim(const std::string& s);
std::string lower(const std::string& s);
// Stata's minimal-abbreviation match: `w` names `full` when it is a prefix of
// at least `minLen` characters.
bool abbrev(const std::string& w, const std::string& full, size_t minLen);

}  // namespace piet::handlers::mi
