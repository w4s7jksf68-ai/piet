// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Multiple imputation: the mi data model (styles, declaration, registration)
// and the subcommands that manage it -- set, query, describe, register,
// unregister, unset, update, reset, convert, extract, misstable, xeq, varying,
// passive, reshape. See mi_internal.h for the model.
#include "mi_internal.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <map>
#include <set>
#include <sstream>

#include "estimator_command_support.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/loops.h"
#include "piet/serset.h"

namespace piet::handlers::mi {

// ---------------------------------------------------------------------------
// small text helpers
// ---------------------------------------------------------------------------

std::string trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return std::string();
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string lower(const std::string& s) {
  std::string o = s;
  for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return o;
}

std::vector<std::string> words(const std::string& text) {
  std::vector<std::string> out;
  std::istringstream is(text);
  for (std::string w; is >> w;) out.push_back(w);
  return out;
}

bool abbrev(const std::string& w, const std::string& full, size_t minLen) {
  return w.size() >= minLen && w.size() <= full.size() && full.compare(0, w.size(), w) == 0;
}

std::pair<std::string, std::string> splitComma(const std::string& text) {
  int depth = 0;
  bool q = false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '"') q = !q;
    if (q) continue;
    if (c == '(' || c == '[') ++depth;
    if (c == ')' || c == ']') --depth;
    if (c == ',' && depth == 0) return {text.substr(0, i), text.substr(i + 1)};
  }
  return {text, std::string()};
}

namespace {

struct Opt {
  std::string name;  // lower case as typed
  std::string arg;
  bool hasArg = false;
};

std::vector<Opt> parseOpts(const std::string& text) {
  std::vector<Opt> out;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    if (i >= text.size()) break;
    size_t j = i;
    while (j < text.size() && !std::isspace(static_cast<unsigned char>(text[j])) && text[j] != '(') ++j;
    Opt o;
    o.name = lower(text.substr(i, j - i));
    if (j < text.size() && text[j] == '(') {
      int depth = 0;
      size_t k = j;
      for (; k < text.size(); ++k) {
        if (text[k] == '(') ++depth;
        if (text[k] == ')' && --depth == 0) break;
      }
      o.arg = text.substr(j + 1, k - j - 1);
      o.hasArg = true;
      j = k + 1;
    }
    out.push_back(o);
    i = j;
  }
  return out;
}

ojson notAllowed(const std::string& opt) { return rcError("option " + opt + " not allowed", 198); }

std::string joinWords(const std::vector<std::string>& v) {
  std::string o;
  for (const auto& w : v) o += (o.empty() ? "" : " ") + w;
  return o;
}

bool contains(const std::vector<std::string>& v, const std::string& x) {
  return std::find(v.begin(), v.end(), x) != v.end();
}

ojson displayBlock(const std::string& text) {
  ojson b;
  b["type"] = "display";
  b["text"] = text;
  return b;
}

// No output at all, as Stata's mi subcommands print nothing when they have nothing to note (bank:
// mi set wide/mlong/flong de831eef fd713922 5cea0971, mi register 69abf06c 87561c41, mi update
// e889bfc4, mi convert 1c1aeaad 3ac5bc7d, mi extract 983abac5). An empty array adds no block.
ojson noOutput() { return ojson::array(); }

ojson okBlock(std::vector<ojson> blocks) {
  if (blocks.size() == 1) return blocks.front();
  ojson a = ojson::array();
  for (auto& b : blocks) a.push_back(std::move(b));
  return a;
}

std::string fmtCount(long long v) {
  // %11.0fc
  std::string d = std::to_string(v < 0 ? -v : v);
  std::string o;
  for (size_t i = 0; i < d.size(); ++i) {
    if (i > 0 && (d.size() - i) % 3 == 0) o += ',';
    o += d[i];
  }
  if (v < 0) o = "-" + o;
  if (o.size() < 11) o = std::string(11 - o.size(), ' ') + o;
  return o;
}

bool isNumericVar(SessionState& s, const std::string& v) {
  Datastore* ds = s.datastore();
  if (ds == nullptr || !ds->has(v)) return false;
  const std::string t = ds->dtype(v);
  return t != "factor" && t.rfind("str", 0) != 0;
}

bool hasVar(SessionState& s, const std::string& v) {
  Datastore* ds = s.datastore();
  return ds != nullptr && ds->has(v);
}

std::string typeOf(SessionState& s, const std::string& v) {
  Datastore* ds = s.datastore();
  if (ds == nullptr) return "double";
  std::string t = serset::storageType(s, *ds, v);
  return t.empty() ? "double" : t;
}

long long nObs(SessionState& s) {
  Datastore* ds = s.datastore();
  return ds == nullptr ? 0 : ds->nRows();
}

// One preserved copy of the data, restored when it goes out of scope unless
// released. It runs at its own program level so a copy the user preserved is
// never touched ([P] preserve: one copy per program level).
class Snapshot {
 public:
  explicit Snapshot(SessionState& s) : s_(s) {
    ++s_.progCallDepth;
    ok_ = run(s_, "preserve", &err_);
    if (!ok_) --s_.progCallDepth;
  }
  ~Snapshot() {
    if (!ok_) return;
    ojson e;
    if (!kept_) (void)run(s_, "restore", &e);
    else (void)run(s_, "restore, not", &e);
    --s_.progCallDepth;
  }
  bool ok() const { return ok_; }
  const ojson& error() const { return err_; }
  // Put the copy back now and keep it (`restore, preserve`).
  bool restoreKeep(ojson* e) { return run(s_, "restore, preserve", e); }
  // The data as they are now are the result: drop the copy.
  void keep() { kept_ = true; }

 private:
  SessionState& s_;
  bool ok_ = false;
  bool kept_ = false;
  ojson err_;
};

// The varlist `spec` unabbreviated; r(111) for a name that is not a variable.
bool unab(SessionState& s, const std::string& spec, std::vector<std::string>* out, ojson* err) {
  if (trim(spec).empty()) {
    out->clear();
    return true;
  }
  return e3::expandVars(spec, s, out, err);
}

bool isSystemVar(const std::string& v) { return v.rfind("_mi_", 0) == 0; }

// _<m>_<name> for some m >= 1.
bool isWideVar(const std::string& v, const Decl& d) {
  if (d.style != "wide" || v.size() < 4 || v[0] != '_') return false;
  size_t i = 1;
  while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) ++i;
  if (i == 1 || i >= v.size() || v[i] != '_') return false;
  const std::string base = v.substr(i + 1);
  return contains(d.ivars, base) || contains(d.pvars, base);
}

std::string timeText(double secs) {
  // %tc of secs*1000 in the default %tc form: ddmonYYYY hh:mm:ss
  const long long t = static_cast<long long>(std::floor(secs));
  long long days = t / 86400;
  long long rem = t - days * 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  // days since 01jan1960 -> civil date
  long long z = days - 3653 + 719468;  // 1970-01-01 is day 3653 after 1960-01-01
  const long long era = (z >= 0 ? z : z - 146096) / 146097;
  const long long doe = z - era * 146097;
  const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  long long y = yoe + era * 400;
  const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const long long mp = (5 * doy + 2) / 153;
  const long long dd = doy - (153 * mp + 2) / 5 + 1;
  const long long mm = mp < 10 ? mp + 3 : mp - 9;
  if (mm <= 2) ++y;
  static const char* mon[] = {"jan", "feb", "mar", "apr", "may", "jun",
                              "jul", "aug", "sep", "oct", "nov", "dec"};
  char buf[64];
  std::snprintf(buf, sizeof buf, "%02lld%s%lld %02lld:%02lld:%02lld", dd, mon[mm - 1], y, rem / 3600,
                (rem / 60) % 60, rem % 60);
  return buf;
}

// "5 seconds ago", "approximately 10 minutes ago", ...
std::string agoText(double d) {
  auto num = [](double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.0f", v);
    return std::string(b);
  };
  if (d < 60) return num(d) + (d == 1 ? " second" : " seconds") + " ago";
  d = std::floor(d / 60);
  if (d < 60) return "approximately " + num(d) + (d == 1 ? " minute" : " minutes") + " ago";
  d = std::floor(d / 60);
  if (d < 60) return "approximately " + num(d) + " hours ago";
  d = std::floor(d / 60);
  return num(d) + (d == 1 ? " day" : " days") + " ago";
}

}  // namespace

// ---------------------------------------------------------------------------
// declaration
// ---------------------------------------------------------------------------

ojson rcError(const std::string& msg, int rc) {
  return e3::rcError(msg, rc, rc == 199 ? "unrecognized_command" : "syntax_error");
}

bool run(SessionState& s, const std::string& line, ojson* err) { return e3::runLine(line, s, err); }

std::string dtaChar(const SessionState& s, const std::string& name) {
  for (const auto& c : s.characteristics)
    if (c.varname == "_dta" && c.charname == name) return c.value;
  return std::string();
}

std::optional<Decl> readDecl(const SessionState& s) {
  if (!s.hasData()) return std::nullopt;
  if (dtaChar(s, "_mi_marker") != "_mi_ds_1") return std::nullopt;
  Decl d;
  d.style = trim(dtaChar(s, "_mi_style"));
  if (d.style.empty()) return std::nullopt;
  const std::string M = trim(dtaChar(s, "_mi_M"));
  d.M = M.empty() ? 0 : std::atoi(M.c_str());
  d.ivars = words(dtaChar(s, "_mi_ivars"));
  d.pvars = words(dtaChar(s, "_mi_pvars"));
  d.rvars = words(dtaChar(s, "_mi_rvars"));
  d.name = trim(dtaChar(s, "_mi_name"));
  d.N = std::atoll(dtaChar(s, "_mi_N").c_str());
  d.n = std::atoll(dtaChar(s, "_mi_n").c_str());
  return d;
}

double nowStataSeconds() {
  const std::time_t t = std::time(nullptr);
  std::tm lt{};
#ifdef _WIN32
  localtime_s(&lt, &t);
#else
  localtime_r(&t, &lt);
#endif
  // days from 01jan1960 to the local civil date
  long long y = lt.tm_year + 1900;
  const long long m = lt.tm_mon + 1;
  const long long d = lt.tm_mday;
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const long long yoe = y - era * 400;
  const long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const long long days1970 = era * 146097 + doe - 719468;
  const long long days = days1970 + 3653;
  return static_cast<double>(days * 86400 + lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec);
}

bool stampUpdate(SessionState& s, ojson* err) {
  char b[32];
  std::snprintf(b, sizeof b, "%.0f", nowStataSeconds());
  return run(s, std::string("char _dta[_mi_update] ") + b, err);
}

bool zapChars(SessionState& s, ojson* err) {
  for (const char* c : {"_mi_style", "_mi_M", "_mi_ivars", "_mi_pvars", "_mi_rvars", "_mi_N",
                        "_mi_n", "_mi_name", "_mi_update", "_mi_marker", "_mi_m"})
    if (!dtaChar(s, c).empty() && !run(s, std::string("char _dta[") + c + "]", err)) return false;
  return true;
}

bool writeDecl(SessionState& s, const Decl& d, ojson* err) {
  auto set = [&](const std::string& name, const std::string& value) {
    if (value.empty()) {
      if (dtaChar(s, name).empty()) return true;
      return run(s, "char _dta[" + name + "]", err);
    }
    return run(s, "char _dta[" + name + "] " + value, err);
  };
  if (!set("_mi_style", d.style) || !set("_mi_M", std::to_string(d.M)) ||
      !set("_mi_ivars", joinWords(d.ivars)) || !set("_mi_pvars", joinWords(d.pvars)) ||
      !set("_mi_rvars", joinWords(d.rvars)))
    return false;
  if (d.style == "mlong") {
    if (!set("_mi_N", std::to_string(d.N)) || !set("_mi_n", std::to_string(d.n))) return false;
  } else if (d.style == "flong") {
    if (!set("_mi_N", std::to_string(d.N)) || !set("_mi_n", "")) return false;
  } else {
    if (!set("_mi_N", "") || !set("_mi_n", "")) return false;
  }
  if (!set("_mi_name", d.style == "flongsep" ? d.name : "")) return false;
  return set("_mi_marker", "_mi_ds_1");
}

std::optional<ojson> assertSet(SessionState& s, Decl* out) {
  if (!s.hasData() || (nObs(s) == 0 && s.datastore() != nullptr && s.datastore()->nCols() == 0))
    return rcError("no data in memory", 119);
  const std::string marker = dtaChar(s, "_mi_marker");
  if (marker == "select") return rcError("data in memory are from mi select", 119);
  auto d = readDecl(s);
  if (!d) {
    if (!marker.empty() && marker != "_mi_ds_1")
      return rcError("data mi set by a more modern version of mi", 610);
    return rcError("data not mi set", 119);
  }
  if (out != nullptr) *out = *d;
  return std::nullopt;
}

std::string mapStyle(const std::string& w) {
  const size_t l = w.size();
  if (l > 0 && w == std::string("flongsep").substr(0, std::max<size_t>(6, l))) return "flongsep";
  if (l > 0 && w == std::string("flong").substr(0, std::max<size_t>(2, l))) return "flong";
  if (l > 0 && w == std::string("mlong").substr(0, std::max<size_t>(2, l))) return "mlong";
  if (l > 0 && w == std::string("wide").substr(0, std::max<size_t>(1, l))) return "wide";
  return std::string();
}

long long countIf(SessionState& s, const std::string& cond, ojson* err) {
  const std::string line = cond.empty() ? "count" : "count if " + cond;
  if (!run(s, line, err)) return -1;
  const double* v = s.eval.rValues.find("N");
  return v ? static_cast<long long>(*v) : -1;
}

// ---------------------------------------------------------------------------
// style conversions
// ---------------------------------------------------------------------------

namespace {

std::vector<std::string> varying(const Decl& d) {
  std::vector<std::string> v = d.ivars;
  v.insert(v.end(), d.pvars.begin(), d.pvars.end());
  return v;
}

bool compressId(SessionState& s, ojson* err) {
  return run(s, "compress _mi_id", err);
}

// wide -> flong: every observation once per m; the m-th copy takes _<m>_<v>.
bool wideToFlong(SessionState& s, Decl& d, ojson* err) {
  const auto vars = varying(d);
  if (!run(s, "generate long _mi_id = _n", err) || !compressId(s, err)) return false;
  if (d.M > 0 && !run(s, "expand " + std::to_string(d.M + 1), err)) return false;
  if (!run(s, "sort _mi_id, stable", err) ||
      !run(s, "by _mi_id: generate int _mi_m = _n - 1", err))
    return false;
  for (int m = 1; m <= d.M; ++m)
    for (const auto& v : vars) {
      const std::string w = "_" + std::to_string(m) + "_" + v;
      if (!run(s, "replace " + v + " = " + w + " if _mi_m == " + std::to_string(m), err) ||
          !run(s, "drop " + w, err))
        return false;
    }
  if (!run(s, "replace _mi_miss = . if _mi_m > 0", err) || !run(s, "order _mi_miss _mi_m _mi_id, last", err) ||
      !run(s, "sort _mi_m _mi_id", err))
    return false;
  d.style = "flong";
  d.N = countIf(s, "_mi_m == 0", err);
  d.n = 0;
  return d.N >= 0;
}

// flong -> wide: m=0 keeps the observation; _<m>_<v> takes the m-th copy's value.
bool flongToWide(SessionState& s, Decl& d, ojson* err) {
  const auto vars = varying(d);
  if (!run(s, "sort _mi_id _mi_m", err)) return false;
  for (int m = 1; m <= d.M; ++m)
    for (const auto& v : vars) {
      const std::string w = "_" + std::to_string(m) + "_" + v;
      if (!run(s, "by _mi_id: generate " + typeOf(s, v) + " " + w + " = " + v + "[" +
                      std::to_string(m + 1) + "]",
               err))
        return false;
    }
  if (!run(s, "keep if _mi_m == 0", err) || !run(s, "sort _mi_id", err) ||
      !run(s, "drop _mi_m _mi_id", err))
    return false;
  // _<m>_<v> sit after _mi_miss, m-major, as wide keeps them.
  std::string order;
  for (int m = 1; m <= d.M; ++m)
    for (const auto& v : vars) order += " _" + std::to_string(m) + "_" + v;
  if (!order.empty() && !run(s, "order _mi_miss" + order + ", last", err)) return false;
  d.style = "wide";
  d.N = d.n = 0;
  return true;
}

// flong -> mlong: drop the m>0 copies of the complete observations.
bool flongToMlong(SessionState& s, Decl& d, ojson* err) {
  if (!run(s, "sort _mi_id _mi_m", err) ||
      !run(s, "by _mi_id: generate byte __mi_keep = _mi_m == 0 | _mi_miss[1] == 1", err) ||
      !run(s, "keep if __mi_keep", err) || !run(s, "drop __mi_keep", err) ||
      !run(s, "sort _mi_m _mi_id", err))
    return false;
  d.style = "mlong";
  d.N = countIf(s, "_mi_m == 0", err);
  d.n = countIf(s, "_mi_m == 0 & _mi_miss == 1", err);
  return d.N >= 0 && d.n >= 0;
}

// mlong -> flong: the complete observations get their m=0 values in every m.
bool mlongToFlong(SessionState& s, Decl& d, ojson* err) {
  if (d.M > 0) {
    if (!run(s, "expand " + std::to_string(d.M + 1) + " if _mi_m == 0 & _mi_miss == 0", err) ||
        !run(s, "sort _mi_id _mi_m, stable", err) || !run(s, "by _mi_id: replace _mi_m = _n - 1", err) ||
        !run(s, "replace _mi_miss = . if _mi_m > 0", err))
      return false;
  }
  if (!run(s, "sort _mi_m _mi_id", err)) return false;
  d.style = "flong";
  d.N = countIf(s, "_mi_m == 0", err);
  d.n = 0;
  return d.N >= 0;
}

}  // namespace

bool convertStyle(SessionState& s, Decl& d, const std::string& to, ojson* err) {
  if (d.style == to) return true;
  if (d.style == "flongsep" || to == "flongsep") {
    *err = rcError("cannot convert from style " + d.style + " to " + to, 198);
    return false;
  }
  if (d.style == "wide" && !wideToFlong(s, d, err)) return false;
  if (d.style == "mlong" && !mlongToFlong(s, d, err)) return false;
  // now flong
  if (to == "wide" && !flongToWide(s, d, err)) return false;
  if (to == "mlong" && !flongToMlong(s, d, err)) return false;
  return writeDecl(s, d, err);
}

bool updateMiss(SessionState& s, const Decl& d, ojson* err) {
  std::string cond;
  for (const auto& v : d.ivars) cond += (cond.empty() ? "" : " | ") + v + " == .";
  if (cond.empty()) cond = "0";
  if (d.style == "wide" || d.style == "flongsep")
    return run(s, "replace _mi_miss = (" + cond + ")", err);
  return run(s, "replace _mi_miss = (" + cond + ") if _mi_m == 0", err);
}

bool certifyProper(SessionState& s, Decl& d, ojson* err) {
  const std::string style = d.style;
  if (style == "flongsep") return updateMiss(s, d, err);
  // Remember who was incomplete, recompute, report.
  const std::string m0 = (style == "wide") ? "" : " & _mi_m == 0";
  if (!run(s, "generate byte __mi_old = _mi_miss", err)) return false;
  if (style == "mlong" && d.M > 0) {
    // Expand with the old marks (the m>0 rows that exist), then recompute.
    Decl f = d;
    if (!mlongToFlong(s, f, err)) return false;
    d = f;
  }
  if (!updateMiss(s, d, err)) return false;
  const long long nowInc = countIf(s, "_mi_miss == 1 & __mi_old == 0" + m0, err);
  const long long nowCom = countIf(s, "_mi_miss == 0 & __mi_old == 1" + m0, err);
  if (nowInc < 0 || nowCom < 0 || !run(s, "drop __mi_old", err)) return false;
  // complete values carried into every m
  if (d.M > 0) {
    if (d.style == "wide") {
      for (int m = 1; m <= d.M; ++m) {
        for (const auto& v : d.ivars)
          if (!run(s, "replace _" + std::to_string(m) + "_" + v + " = " + v + " if " + v + " != .", err))
            return false;
        for (const auto& v : d.pvars)
          if (!run(s, "replace _" + std::to_string(m) + "_" + v + " = " + v + " if !_mi_miss", err))
            return false;
      }
    } else {
      if (!run(s, "sort _mi_id _mi_m", err)) return false;
      for (const auto& v : d.ivars)
        if (!run(s, "by _mi_id: replace " + v + " = " + v + "[1] if _mi_m > 0 & " + v + "[1] != .", err))
          return false;
      for (const auto& v : d.pvars)
        if (!run(s, "by _mi_id: replace " + v + " = " + v + "[1] if _mi_m > 0 & _mi_miss[1] == 0", err))
          return false;
      for (const auto& v : d.rvars)
        if (!run(s, "by _mi_id: replace " + v + " = " + v + "[1] if _mi_m > 0", err)) return false;
      if (!run(s, "sort _mi_m _mi_id", err)) return false;
      if (style == "mlong" && !flongToMlong(s, d, err)) return false;
    }
  }
  if (d.style == "mlong") {
    d.N = countIf(s, "_mi_m == 0", err);
    d.n = countIf(s, "_mi_m == 0 & _mi_miss == 1", err);
  } else if (d.style == "flong") {
    d.N = countIf(s, "_mi_m == 0", err);
  }
  (void)nowInc;
  (void)nowCom;
  // making the data proper is an update ([MI] mi update): its time is recorded
  return writeDecl(s, d, err) && stampUpdate(s, err);
}

namespace {

// The "(# m=0 obs now marked as incomplete)" notes of a _mi_miss update.
std::vector<ojson> missNotes(long long before, long long after) {
  std::vector<ojson> out;
  if (after > before)
    out.push_back(displayBlock("(" + std::to_string(after - before) + " m=0 obs now marked as incomplete)"));
  else if (after < before)
    out.push_back(displayBlock("(" + std::to_string(before - after) + " m=0 obs now marked as complete)"));
  return out;
}

long long incompleteCount(SessionState& s, const Decl& d, ojson* err) {
  if (d.style == "wide" || d.style == "flongsep") return countIf(s, "_mi_miss == 1", err);
  return countIf(s, "_mi_miss == 1 & _mi_m == 0", err);
}

void beginR(SessionState& s) {
  eval::replaceRClass(s.eval);
  s.eval.rClassCmd = "mi";
}

ojson failed(const ojson& e) { return e; }

}  // namespace

// ---------------------------------------------------------------------------
// mi set
// ---------------------------------------------------------------------------

namespace {

ojson alreadySet(const Decl& d, const std::string& newStyle) {
  const std::string full = d.style == "flongsep" ? "flongsep " + d.name : d.style;
  std::string msg = "data already mi set " + full;
  if (d.style == "flongsep" && newStyle == "flongsep")
    msg += "\n    type mi copy <name> to copy data to new name and to use the new copy";
  else
    msg += "\n    type mi convert " + newStyle + " to convert data to " + newStyle + " format";
  return rcError(msg, 459);
}

ojson setM(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  // `mi set M = #`, `+= #`, `-= #`
  std::string rest = trim(raw.substr(1));
  std::string op;
  if (rest.rfind("+=", 0) == 0 || rest.rfind("-=", 0) == 0) op = rest.substr(0, 2);
  else if (!rest.empty() && rest[0] == '=') op = "=";
  else {
    const std::string w = words(rest).empty() ? std::string() : words(rest)[0];
    return rcError(w + " found where =, +=, or -= expected", 198);
  }
  const std::string num = trim(rest.substr(op.size()));
  char* endp = nullptr;
  const long v = std::strtol(num.c_str(), &endp, 10);
  if (num.empty() || (endp != nullptr && *endp != '\0'))
    return rcError(num + " found where # expected", 198);
  long long next = d.M;
  if (op == "=") next = v;
  else if (op == "+=") next = static_cast<long long>(d.M) + v;
  else next = static_cast<long long>(d.M) - v;
  // A resulting M outside 0..1000 is refused, whatever the operator (mi_cmd_set.ado's rule).
  if (next < 0 || next > 1000)
    return rcError("mi set M " + op + " " + num + " results in M = " + std::to_string(next) +
                       "\n    M must be between 0 and 1000, inclusive",
                   198);
  const int target = static_cast<int>(next);
  beginR(s);
  // An unchanged M is said so (mi_cmd_set.ado's note; the bank has no cell).
  if (target == d.M)
    return displayBlock("(number of imputations M = " + std::to_string(d.M) + " unchanged)");
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi set M` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  ojson err;
  const std::string style = d.style;
  if (!convertStyle(s, d, "flong", &err)) return failed(err);
  if (target > d.M) {
    if (!run(s, "expand " + std::to_string(target - d.M + 1) + " if _mi_m == 0", &err) ||
        !run(s, "sort _mi_m _mi_id, stable", &err) ||
        !run(s, "by _mi_m _mi_id: replace _mi_m = " + std::to_string(d.M) + " + _n - 1 if _n > 1",
             &err) ||
        !run(s, "replace _mi_miss = . if _mi_m > 0", &err) || !run(s, "sort _mi_m _mi_id", &err))
      return failed(err);
  } else {
    if (!run(s, "drop if _mi_m > " + std::to_string(target), &err)) return failed(err);
  }
  const int added = target - d.M;
  d.M = target;
  if (!writeDecl(s, d, &err) || !convertStyle(s, d, style, &err) || !stampUpdate(s, &err))
    return failed(err);
  if (added > 0)
    return displayBlock("(" + std::to_string(added) + (added == 1 ? " imputation" : " imputations") +
                        " added; M = " + std::to_string(d.M) + ")");
  return displayBlock("(" + std::to_string(-added) + (added == -1 ? " imputation" : " imputations") +
                      " dropped; M = " + std::to_string(d.M) + ")");
}

}  // namespace

ojson miSet(const std::string& raw, SessionState& s) {
  const std::string text = trim(raw);
  if (!text.empty() && (text[0] == 'm' || text[0] == 'M') &&
      (text.size() == 1 || std::string(" =+-").find(text[1]) != std::string::npos))
    return setM(text, s);
  if (text.empty() || text[0] == ',') {
    const auto opts = parseOpts(text.empty() ? std::string() : text.substr(1));
    bool clear = false;
    std::string other;
    for (const auto& o : opts) {
      if (abbrev(o.name, "clear", 5)) clear = true;
      else other += " " + o.name;
    }
    if (clear) return miUnset("," + other, s);
    if (!other.empty()) {
      Decl d;
      if (auto e = assertSet(s, &d)) return *e;
      return alreadySet(d, d.style);
    }
    return miQuery("", s);
  }
  std::vector<std::string> w = words(splitComma(text).first);
  const std::string style = mapStyle(w[0]);
  if (style.empty())
    return rcError(w[0] + ": invalid style\n    styles are wide, mlong, flong, and flongsep", 198);
  std::string name;
  size_t used = 1;
  if (style == "flongsep") {
    if (w.size() < 2) return rcError("nothing found where name expected", 198);
    name = w[1];
    used = 2;
    if (!(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_'))
      return rcError(name + " invalid name", 198);
  }
  if (w.size() > used) return rcError("invalid '" + w[used] + "'", 198);
  if (!trim(splitComma(text).second).empty())
    return notAllowed(parseOpts(splitComma(text).second)[0].name);
  if (!s.hasData()) return rcError("no observations", 2000);
  if (auto d = readDecl(s)) {
    if (d->style == style) {
      if (style == "flongsep" && d->name != name) return alreadySet(*d, style);
      beginR(s);
      return noOutput();
    }
    return alreadySet(*d, style);
  }
  if (nObs(s) == 0) return rcError("no observations", 2000);
  ojson err;
  if (style != "wide")
    for (const char* v : {"_mi_miss", "_mi_m", "_mi_id"})
      if (hasVar(s, v)) return rcError("variable " + std::string(v) + " already defined", 110);
  if (style == "wide" && hasVar(s, "_mi_miss")) return rcError("variable _mi_miss already defined", 110);
  beginR(s);
  Decl d;
  d.style = style == "flongsep" ? "flong" : style;
  d.M = 0;
  if (!run(s, "generate byte _mi_miss = 0", &err) ||
      !run(s, "label variable _mi_miss \"Incomplete observation\"", &err))
    return failed(err);
  if (style != "wide") {
    if (!run(s, "generate int _mi_m = 0", &err) ||
        !run(s, "label variable _mi_m \"Imputation number\"", &err) ||
        !run(s, "generate long _mi_id = _n", &err) ||
        !run(s, "label variable _mi_id \"Observation ID\"", &err) || !compressId(s, &err))
      return failed(err);
    d.N = nObs(s);
    d.n = 0;
  }
  if (!writeDecl(s, d, &err) || !stampUpdate(s, &err)) return failed(err);
  if (style == "flongsep") {
    // m=0 stays in memory without _mi_m and is saved as <name>.dta; with
    // M = 0 there are no _<m>_<name>.dta files.
    d.style = "flongsep";
    d.name = name;
    if (!run(s, "drop _mi_m", &err) || !writeDecl(s, d, &err) ||
        !run(s, "save \"" + name + "\", replace", &err))
      return failed(err);
    return displayBlock("(file " + name + ".dta created)");
  }
  return noOutput();
}

// ---------------------------------------------------------------------------
// mi query
// ---------------------------------------------------------------------------

ojson miQuery(const std::string& raw, SessionState& s) {
  if (!trim(raw).empty()) {
    const auto pc = splitComma(raw);
    if (!trim(pc.first).empty()) return rcError("invalid syntax", 198);
    const auto opts = parseOpts(pc.second);
    if (!opts.empty()) return notAllowed(opts[0].name);
  }
  beginR(s);
  auto d = readDecl(s);
  if (!d) {
    const std::string marker = s.hasData() ? dtaChar(s, "_mi_marker") : std::string();
    if (marker == "select") return rcError("data in memory are from mi select", 119);
    s.eval.rValues.set("update", std::numeric_limits<double>::quiet_NaN());
    s.eval.rValues.set("m", 0.0);
    s.eval.rValues.set("M", 0.0);
    return displayBlock("(data not mi set)");
  }
  s.eval.rStrings.set("style", d->style);
  s.eval.rValues.set("M", d->M);
  std::string text = "data mi set " + d->style;
  if (d->style == "flongsep") {
    s.eval.rStrings.set("name", d->name);
    text += " " + d->name;
  }
  text += ", M = " + std::to_string(d->M);
  const std::string up = trim(dtaChar(s, "_mi_update"));
  if (!up.empty()) {
    const double t = std::atof(up.c_str());
    const double secs = nowStataSeconds() - t;
    s.eval.rValues.set("update", secs);
    text += "\nlast mi update " + timeText(t) + ", " + agoText(secs);
  } else {
    s.eval.rValues.set("update", std::numeric_limits<double>::quiet_NaN());
  }
  return displayBlock(text);
}

// ---------------------------------------------------------------------------
// mi describe
// ---------------------------------------------------------------------------

ojson miDescribe(const std::string& raw, SessionState& s) {
  // "seconds since the last update" as of the command, read before the counts
  // below (each a subprocess round trip) can carry it past a second boundary
  const double startedAt = nowStataSeconds();
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto pc = splitComma(raw);
  const std::string pre = trim(pc.first);
  if (!pre.empty()) {
    const auto w = words(pre);
    if (w[0] == "if") return rcError("if not allowed", 101);
    if (w[0] == "in") return rcError("in not allowed", 101);
    return rcError("varlist not allowed", 101);
  }
  bool detail = false, notime = false, noupdate = false;
  for (const auto& o : parseOpts(pc.second)) {
    if (abbrev(o.name, "detail", 1) && !o.hasArg) detail = true;
    else if (abbrev(o.name, "notime", 4) && !o.hasArg) notime = true;
    else if (abbrev(o.name, "noupdate", 4) && !o.hasArg) noupdate = true;
    else return notAllowed(o.name + (o.hasArg ? "(" + o.arg + ")" : ""));
  }
  ojson err;
  if (detail && !noupdate) {
    if (!certifyProper(s, d, &err)) return failed(err);
  }
  const std::string m0 = (d.style == "wide" || d.style == "flongsep") ? "" : " & _mi_m == 0";
  const long long incomplete = incompleteCount(s, d, &err);
  const long long total = (d.style == "wide" || d.style == "flongsep") ? nObs(s)
                                                                       : countIf(s, "_mi_m == 0", &err);
  if (incomplete < 0 || total < 0) return failed(err);
  const long long complete = total - incomplete;
  std::string sysvars = d.style == "wide" ? "_mi_miss"
                        : d.style == "flongsep" ? "_mi_id _mi_miss"
                                                : "_mi_m _mi_id _mi_miss";
  std::vector<std::string> missI, hardI, missP, ivarTxt, pvarTxt;
  for (const auto& v : d.ivars) {
    const long long a = countIf(s, v + " == ." + m0, &err);
    const long long b = countIf(s, v + " > ." + m0, &err);
    if (a < 0 || b < 0) return failed(err);
    missI.push_back(std::to_string(a));
    hardI.push_back(std::to_string(b));
    ivarTxt.push_back(v + "(" + std::to_string(a) + (b ? "+" + std::to_string(b) : "") + ")");
  }
  for (const auto& v : d.pvars) {
    const long long a = countIf(s, v + " >= ." + m0, &err);
    if (a < 0) return failed(err);
    missP.push_back(std::to_string(a));
    pvarTxt.push_back(v + "(" + std::to_string(a) + ")");
  }
  // detail: each imputation's missing counts (system missing for imputed
  // variables, any missing for passive ones), r(_<m>_miss_ivars) /
  // r(_<m>_miss_pvars), and after each variable's m=0 count its m=1..M counts
  // with runs of equal counts written k*n ([MI] mi describe)
  std::vector<std::string> missIm(static_cast<size_t>(std::max(d.M, 0)) + 1),
      missPm(static_cast<size_t>(std::max(d.M, 0)) + 1);
  if (detail && d.M > 0 && d.style != "flongsep") {
    auto runs = [](const std::vector<long long>& v) {
      std::string out;
      for (size_t i = 0; i < v.size();) {
        size_t j = i;
        while (j < v.size() && v[j] == v[i]) ++j;
        const std::string el = (j - i == 1 ? "" : std::to_string(j - i) + "*") + std::to_string(v[i]);
        out += (out.empty() ? "" : ", ") + el;
        i = j;
      }
      return out;
    };
    auto counts = [&](const std::string& v, bool passive, std::vector<long long>* per) {
      for (int m = 1; m <= d.M; ++m) {
        const std::string ms = std::to_string(m);
        std::string cond;
        if (d.style == "wide") cond = "_" + ms + "_" + v + (passive ? " >= ." : " == .");
        else if (d.style == "mlong" && passive)
          cond = v + " >= . & ((_mi_m == 0 & _mi_miss == 0) | _mi_m == " + ms + ")";
        else cond = v + (passive ? " >= ." : " == .") + " & _mi_m == " + ms;
        const long long n = countIf(s, cond, &err);
        if (n < 0) return false;
        per->push_back(n);
      }
      return true;
    };
    for (size_t i = 0; i < d.ivars.size(); ++i) {
      std::vector<long long> per;
      if (!counts(d.ivars[i], false, &per)) return failed(err);
      for (int m = 1; m <= d.M; ++m)
        missIm[m] += (missIm[m].empty() ? "" : " ") + std::to_string(per[static_cast<size_t>(m - 1)]);
      std::string& t = ivarTxt[i];
      t.insert(t.size() - 1, "; " + runs(per));
    }
    for (size_t i = 0; i < d.pvars.size(); ++i) {
      std::vector<long long> per;
      if (!counts(d.pvars[i], true, &per)) return failed(err);
      for (int m = 1; m <= d.M; ++m)
        missPm[m] += (missPm[m].empty() ? "" : " ") + std::to_string(per[static_cast<size_t>(m - 1)]);
      std::string& t = pvarTxt[i];
      t.insert(t.size() - 1, "; " + runs(per));
    }
  }
  // unregistered variables
  std::vector<std::string> unreg;
  if (Datastore* ds = s.datastore()) {
    const auto sys = words(sysvars);
    for (const auto& v : ds->names()) {
      if (isHiddenColumn(v)) continue;
      if (contains(d.ivars, v) || contains(d.pvars, v) || contains(d.rvars, v) || contains(sys, v) ||
          isWideVar(v, d))
        continue;
      unreg.push_back(v);
    }
  }
  beginR(s);
  s.eval.rValues.set("M", d.M);
  s.eval.rValues.set("N_complete", static_cast<double>(complete));
  s.eval.rValues.set("N_incomplete", static_cast<double>(incomplete));
  s.eval.rValues.set("N", static_cast<double>(total));
  s.eval.rStrings.set("style", d.style);
  auto setMacro = [&](const std::string& k, const std::string& v) {
    if (!v.empty()) s.eval.rStrings.set(k, v);
  };
  setMacro("ivars", joinWords(d.ivars));
  setMacro("pvars", joinWords(d.pvars));
  setMacro("rvars", joinWords(d.rvars));
  setMacro("_0_miss_ivars", joinWords(missI));
  setMacro("_0_hard_ivars", joinWords(hardI));
  setMacro("_0_miss_pvars", joinWords(missP));
  for (int m = 1; m <= d.M && m < static_cast<int>(missIm.size()); ++m) {
    setMacro("_" + std::to_string(m) + "_miss_ivars", missIm[m]);
    setMacro("_" + std::to_string(m) + "_miss_pvars", missPm[m]);
  }
  std::ostringstream o;
  o << "\nStyle: " << (d.style == "flongsep" ? d.style + " " + d.name : d.style) << "\n";
  const std::string up = trim(dtaChar(s, "_mi_update"));
  if (!up.empty()) {
    const double t = std::atof(up.c_str());
    const double secs = std::max(0.0, startedAt - t);  // 0 when `detail` just updated
    s.eval.rValues.set("update", secs);
    if (!notime) o << "       last mi update " << timeText(t) << ", " << agoText(secs) << "\n";
  } else {
    s.eval.rValues.set("update", std::numeric_limits<double>::quiet_NaN());
  }
  o << "\nObservations:\n";
  o << "   Complete  " << fmtCount(complete) << "\n";
  o << "   Incomplete" << fmtCount(incomplete) << "  (M = " << d.M
    << (d.M == 1 ? " imputation)" : " imputations)") << "\n";
  o << "   ---------------------\n";
  o << "   Total     " << fmtCount(total) << "\n\n";
  auto line = [&](const std::string& head, const std::vector<std::string>& items) {
    o << "   " << head << items.size() << (items.empty() ? "" : "; " + joinWords(items)) << "\n";
  };
  o << "Variables:\n";
  line("Imputed: ", ivarTxt);
  o << "\n";
  line("Passive: ", pvarTxt);
  o << "\n";
  line("Regular: ", d.rvars);
  o << "\n";
  line("System:  ", words(sysvars));
  o << "\n";
  if (unreg.empty()) o << "   (there are no unregistered variables)";
  else if (unreg.size() == 1) o << "   (there is one unregistered variable; " << unreg[0] << ")";
  else if (unreg.size() < 5)
    o << "   (there are " << unreg.size() << " unregistered variables; " << joinWords(unreg) << ")";
  else o << "   (there are " << unreg.size() << " unregistered variables)";
  return displayBlock(o.str());
}

// ---------------------------------------------------------------------------
// mi register / unregister
// ---------------------------------------------------------------------------

namespace {

std::optional<ojson> checkRegisterable(SessionState& s, const Decl& d, const std::vector<std::string>& vars) {
  for (const auto& v : vars) {
    if (isSystemVar(v)) return rcError("mi register: may not specify mi system variable " + v, 198);
    if (isWideVar(v, d)) return rcError("mi register: may not specify mi wide variable " + v, 198);
  }
  std::set<std::string> seen;
  for (const auto& v : vars)
    if (!seen.insert(v).second) return rcError("variable " + v + " specified more than once", 198);
  (void)s;
  return std::nullopt;
}

}  // namespace

ojson miRegister(const std::string& raw, SessionState& s) {
  const auto w = words(raw);
  const std::string sub = w.empty() ? std::string() : w[0];
  std::string type;
  if (abbrev(sub, "imputed", 3)) type = "imputed";
  else if (abbrev(sub, "passive", 3)) type = "passive";
  else if (abbrev(sub, "regular", 3)) type = "regular";
  else
    return rcError("syntax error\nsyntax is mi register type varlist where type is imputed, passive, or "
                   "regular",
                   198);
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const std::string rest = trim(raw.substr(raw.find(sub) + sub.size()));
  const auto pc = splitComma(rest);
  for (const auto& o : parseOpts(pc.second)) return notAllowed(o.name);
  if (trim(pc.first).empty()) return rcError("varlist required", 100);
  std::vector<std::string> vars;
  ojson err;
  if (!unab(s, pc.first, &vars, &err)) return failed(err);
  if (auto e = checkRegisterable(s, d, vars)) return *e;
  if (type != "regular")
    for (const auto& v : vars)
      if (!isNumericVar(s, v)) return rcError("string variables not allowed in varlist;\n" + v + " is a string variable", 109);
  beginR(s);
  std::vector<ojson> out;
  if (type == "regular") {
    for (const auto& v : vars) {
      if (contains(d.ivars, v)) return rcError("variable " + v + " already registered as imputed", 110);
      if (contains(d.pvars, v)) return rcError("variable " + v + " already registered as passive", 110);
    }
    for (const auto& v : vars) {
      if (contains(d.rvars, v)) out.push_back(displayBlock("(variable " + v + " already registered as regular)"));
      else d.rvars.push_back(v);
    }
    if (!writeDecl(s, d, &err) || !certifyProper(s, d, &err)) return failed(err);
    return out.empty() ? noOutput() : okBlock(out);
  }
  for (const auto& v : vars)
    if (contains(d.rvars, v)) return rcError("variable " + v + " already registered as regular", 110);
  auto& same = type == "imputed" ? d.ivars : d.pvars;
  auto& alt = type == "imputed" ? d.pvars : d.ivars;
  std::vector<std::string> bad, rereg, reg;
  for (const auto& v : vars) {
    if (contains(same, v)) bad.push_back(v);
    else if (contains(alt, v)) rereg.push_back(v);
    else reg.push_back(v);
  }
  if (!bad.empty())
    return rcError(std::string(bad.size() == 1 ? "variable " : "variables ") + joinWords(bad) +
                       " already registered as " + type,
                   110);
  const long long before = incompleteCount(s, d, &err);
  if (before < 0) return failed(err);
  if (!reg.empty()) {
    if (d.style == "wide") {
      for (const auto& v : reg)
        for (int m = 1; m <= d.M; ++m)
          if (hasVar(s, "_" + std::to_string(m) + "_" + v))
            return rcError("variable _" + std::to_string(m) + "_" + v + " already exists", 110);
      for (const auto& v : reg)
        for (int m = 1; m <= d.M; ++m)
          if (!run(s, "generate " + typeOf(s, v) + " _" + std::to_string(m) + "_" + v + " = " + v, &err))
            return failed(err);
    }
    for (const auto& v : reg) same.push_back(v);
    if (!writeDecl(s, d, &err) || !certifyProper(s, d, &err)) return failed(err);
  }
  // Newly registered variables: mlong and flong recount _mi_miss and say how many m=0
  // observations changed; wide marks _mi_miss directly and says nothing (bank 69abf06c,
  // 87561c41 wide: silent; c3038690 mlong: the note).
  const long long mid = incompleteCount(s, d, &err);
  if (mid < 0) return failed(err);
  if (d.style != "wide")
    for (auto& b : missNotes(before, mid)) out.push_back(b);
  if (!rereg.empty()) {
    out.push_back(displayBlock(std::string("(") + (rereg.size() == 1 ? "variable " : "variables ") +
                               joinWords(rereg) + (rereg.size() == 1 ? " was" : " were") +
                               " registered as " + (type == "imputed" ? "passive" : "imputed") +
                               ", now registered as " + type + ")"));
    for (const auto& v : rereg) {
      alt.erase(std::remove(alt.begin(), alt.end(), v), alt.end());
      same.push_back(v);
    }
    if (!writeDecl(s, d, &err) || !certifyProper(s, d, &err)) return failed(err);
  }
  // Re-registered variables: every style makes the data proper and says what changed.
  const long long after = incompleteCount(s, d, &err);
  if (after < 0) return failed(err);
  for (auto& b : missNotes(mid, after)) out.push_back(b);
  return out.empty() ? noOutput() : okBlock(out);
}

ojson miUnregister(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto pc = splitComma(raw);
  for (const auto& o : parseOpts(pc.second)) return notAllowed(o.name);
  if (trim(pc.first).empty()) return rcError("varlist required", 100);
  std::vector<std::string> vars;
  ojson err;
  if (!unab(s, pc.first, &vars, &err)) return failed(err);
  beginR(s);
  const long long before = incompleteCount(s, d, &err);
  std::vector<ojson> out;
  std::vector<std::string> notRegistered;
  for (const auto& v : vars) {
    if (contains(d.ivars, v) || contains(d.pvars, v)) {
      if (d.style == "wide")
        for (int m = 1; m <= d.M; ++m)
          if (!run(s, "capture drop _" + std::to_string(m) + "_" + v, &err)) return failed(err);
      d.ivars.erase(std::remove(d.ivars.begin(), d.ivars.end(), v), d.ivars.end());
      d.pvars.erase(std::remove(d.pvars.begin(), d.pvars.end(), v), d.pvars.end());
    } else if (contains(d.rvars, v)) {
      d.rvars.erase(std::remove(d.rvars.begin(), d.rvars.end(), v), d.rvars.end());
    } else {
      notRegistered.push_back(v);
    }
  }
  // Stata gathers the names that were not registered into one note after the loop.
  if (!notRegistered.empty()) {
    std::string names;
    for (const auto& v : notRegistered) names += (names.empty() ? "" : " ") + v;
    out.push_back(displayBlock(std::string(notRegistered.size() == 1 ? "(variable " : "(variables ") + names +
                               " already unregistered)"));
  }
  if (!writeDecl(s, d, &err) || !certifyProper(s, d, &err)) return failed(err);
  const long long after = incompleteCount(s, d, &err);
  for (auto& b : missNotes(before, after)) out.push_back(b);
  return out.empty() ? noOutput() : okBlock(out);
}

// ---------------------------------------------------------------------------
// mi unset / update / reset
// ---------------------------------------------------------------------------

namespace {

// _get_new_varname: `base`, else _<k>_<base>... the first free name.
std::string newVarName(SessionState& s, const std::string& base) {
  if (!hasVar(s, base)) return base;
  for (int k = 1;; ++k) {
    const std::string c = base + std::to_string(k);
    if (!hasVar(s, c)) return c;
  }
}

}  // namespace

ojson miUnset(const std::string& raw, SessionState& s) {
  const auto pc = splitComma(raw);
  if (!trim(pc.first).empty()) return rcError("invalid syntax", 198);
  bool asis = false;
  for (const auto& o : parseOpts(pc.second)) {
    if (abbrev(o.name, "asis", 4)) asis = true;
    else return notAllowed(o.name);
  }
  ojson err;
  if (asis) {
    beginR(s);
    if (s.hasData() && !zapChars(s, &err)) return failed(err);
    return noOutput();
  }
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  if (!certifyProper(s, d, &err)) return failed(err);
  std::ostringstream o;
  // text placed at 1-based display columns, as `di _col(#)` places it
  auto cols = [](std::initializer_list<std::pair<int, std::string>> cells) {
    std::string line;
    for (const auto& [c, t] : cells) {
      if (static_cast<int>(line.size()) < c - 1) line += std::string(c - 1 - line.size(), ' ');
      else if (!line.empty()) line += ' ';
      line += t;
    }
    return line;
  };
  std::vector<std::pair<std::string, std::string>> ret;
  if (d.style == "wide") {
    const std::string miss = newVarName(s, "mi_miss");
    if (!run(s, "rename _mi_miss " + miss, &err)) return failed(err);
    for (const auto& v : varying(d))
      for (int m = 1; m <= d.M; ++m)
        if (!run(s, "rename _" + std::to_string(m) + "_" + v + " " + v + "_" + std::to_string(m) + "_", &err))
          return failed(err);
    o << "\n" << cols({{13, "Variables"}}) << "\n" << cols({{5, "Original"}, {23, "New"}, {42, "Meaning"}}) << "\n    "
      << std::string(71, '-') << "\n"
      << cols({{5, "_mi_miss"}, {23, miss}, {42, "0=orig-complete, 1=orig-incomplete"}}) << "\n";
    if (d.M > 0) {
      for (const auto& v : d.ivars)
        o << cols({{5, "_#_" + v}, {23, v + "_#_"}, {42, "imputed values of " + v}}) << "\n";
      for (const auto& v : d.pvars)
        o << cols({{5, "_#_" + v}, {23, v + "_#_"}, {42, "values of passive " + v}}) << "\n";
    }
    o << "    " << std::string(71, '-');
    if (d.M == 1) o << "\n    # = 1";
    else if (d.M == 2) o << "\n    # = 1, 2";
    else if (d.M == 3) o << "\n    # = 1, 2, 3";
    else if (d.M > 3) o << "\n    # = 1, 2, ..., " << d.M;
    ret.emplace_back("mi_miss", miss);
  } else if (d.style == "mlong" || d.style == "flong") {
    const std::string id = newVarName(s, "mi_id");
    const std::string miss = newVarName(s, "mi_miss");
    const std::string m = newVarName(s, "mi_m");
    if (!run(s, "rename _mi_id " + id, &err) || !run(s, "rename _mi_miss " + miss, &err) ||
        !run(s, "rename _mi_m " + m, &err))
      return failed(err);
    o << "\n" << cols({{7, "Variables"}}) << "\n" << cols({{5, "Original  New"}, {30, "Meaning"}}) << "\n    "
      << std::string(71, '-') << "\n"
      << cols({{5, "_mi_m"}, {16, m}, {30, "m (imputation); 0=orig, 1, 2, ..."}}) << "\n"
      << cols({{5, "_mi_id"}, {16, id}, {30, "unique m=0 obs identifier; 1, 2, ..."}}) << "\n"
      << cols({{5, "_mi_miss"}, {16, miss}, {30, "0=orig-complete, 1=orig-incomplete, .=marginal"}}) << "\n    "
      << std::string(71, '-');
    ret.emplace_back("mi_id", id);
    ret.emplace_back("mi_miss", miss);
    ret.emplace_back("mi_m", m);
  } else {
    return ojson(eval::engineError("`mi unset` of flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  }
  if (!zapChars(s, &err)) return failed(err);
  beginR(s);
  for (const auto& [k, v] : ret) s.eval.rStrings.set(k, v);
  s.eval.rStrings.set("style", d.style);
  return displayBlock(o.str());
}

ojson miUpdate(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  if (!trim(raw).empty()) {
    const auto pc = splitComma(raw);
    if (!trim(pc.first).empty()) return rcError("invalid syntax", 198);
    for (const auto& o : parseOpts(pc.second)) return notAllowed(o.name);
  }
  ojson err;
  const long long before = incompleteCount(s, d, &err);
  if (before < 0 || !certifyProper(s, d, &err) || !stampUpdate(s, &err)) return failed(err);
  const long long after = incompleteCount(s, d, &err);
  beginR(s);
  auto notes = missNotes(before, after);
  return notes.empty() ? noOutput() : okBlock(notes);
}

ojson miReset(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  auto pc = splitComma(raw);
  std::string body = trim(pc.first);
  std::string ifExpr, expr;
  const auto ifPos = body.find(" if ");
  if (body.rfind("if ", 0) == 0) {
    ifExpr = body.substr(3);
    body.clear();
  } else if (ifPos != std::string::npos) {
    ifExpr = body.substr(ifPos + 4);
    body = body.substr(0, ifPos);
  }
  const auto eq = body.find('=');
  if (eq != std::string::npos) {
    expr = trim(body.substr(eq + 1));
    body = trim(body.substr(0, eq));
  }
  if (trim(body).empty()) return rcError("varlist required", 100);
  std::vector<int> ms;
  for (const auto& o : parseOpts(pc.second)) {
    if (o.name == "m" && o.hasArg) {
      for (const auto& t : words(o.arg)) ms.push_back(std::atoi(t.c_str()));
    } else if (abbrev(o.name, "noupdate", 4)) {
    } else {
      return notAllowed(o.name);
    }
  }
  std::vector<std::string> vars;
  ojson err;
  if (!unab(s, body, &vars, &err)) return failed(err);
  for (const auto& v : vars)
    if (!contains(d.ivars, v) && !contains(d.pvars, v))
      return rcError("variable " + v + " not registered as imputed or passive", 198);
  for (int m : ms)
    if (m < 1 || m > d.M) return rcError("m() out of range", 125);
  beginR(s);
  if (d.M == 0) {
    s.eval.rValues.set("N", 0.0);
    return displayBlock("(M=0; no action taken)");
  }
  if (ms.empty())
    for (int m = 1; m <= d.M; ++m) ms.push_back(m);
  const std::string style = d.style;
  if (!convertStyle(s, d, "flong", &err) || !run(s, "sort _mi_id _mi_m", &err)) return failed(err);
  long long changed = 0;
  for (const auto& v : vars)
    for (int m : ms) {
      const std::string rhs = expr.empty() ? v + "[1]" : "(" + expr + ")";
      std::string cond = "_mi_m == " + std::to_string(m) + (ifExpr.empty() ? "" : " & (" + ifExpr + ")");
      const long long before = countIf(s, "0", &err);
      (void)before;
      if (!run(s, "by _mi_id: generate double __mi_new = " + rhs, &err)) return failed(err);
      const long long n = countIf(s, cond + " & __mi_new != " + v, &err);
      if (n < 0 || !run(s, "replace " + v + " = __mi_new if " + cond, &err) ||
          !run(s, "drop __mi_new", &err))
        return failed(err);
      changed += n;
    }
  if (!run(s, "sort _mi_m _mi_id", &err) || !convertStyle(s, d, style, &err) || !stampUpdate(s, &err))
    return failed(err);
  s.eval.rValues.set("N", static_cast<double>(changed));
  return displayBlock("(" + std::to_string(changed) + " value" + (changed == 1 ? "" : "s") + " reset)");
}

// ---------------------------------------------------------------------------
// mi convert / extract
// ---------------------------------------------------------------------------

ojson miConvert(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto pc = splitComma(raw);
  const auto w = words(pc.first);
  if (w.empty()) return rcError("must specify dataset style", 198);
  const std::string to = mapStyle(w[0]);
  if (to.empty()) return rcError(w[0] + ": invalid style\n    styles are wide, mlong, flong, and flongsep", 198);
  bool clear = false;
  for (const auto& o : parseOpts(pc.second)) {
    if (abbrev(o.name, "clear", 5)) clear = true;
    else if (abbrev(o.name, "noupdate", 4) || o.name == "replace") {
    } else {
      return notAllowed(o.name);
    }
  }
  if (to == "flongsep" || d.style == "flongsep")
    return ojson(eval::engineError("`mi convert` to or from flongsep is not implemented in this version of PIET",
                                   "unsupported_command"));
  if (w.size() > 1) return rcError("invalid '" + w[1] + "'", 198);
  beginR(s);
  if (d.style == to) return displayBlock("(data already " + to + ")");
  if (s.datasetChanged && !clear) return rcError("no; dataset in memory has changed since last saved", 4);
  const bool changed = s.datasetChanged;
  ojson err;
  if (!certifyProper(s, d, &err) || !convertStyle(s, d, to, &err) || !stampUpdate(s, &err)) return failed(err);
  s.datasetChanged = changed;
  return noOutput();
}

ojson miExtract(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto pc = splitComma(raw);
  const auto w = words(pc.first);
  if (w.empty()) return rcError("invalid syntax", 198);
  const std::string mtxt = w[0];
  bool clear = false;
  std::string esample;
  for (const auto& o : parseOpts(pc.second)) {
    if (abbrev(o.name, "clear", 5)) clear = true;
    else if (abbrev(o.name, "esample", 5) && o.hasArg) esample = o.arg;
    else return notAllowed(o.name);
  }
  char* endp = nullptr;
  const long m = std::strtol(mtxt.c_str(), &endp, 10);
  if (mtxt.empty() || *endp != '\0') return rcError("syntax error\n    " + mtxt + " found where # expected", 198);
  if (w.size() > 1) return rcError("invalid '" + w[1] + "'", 198);
  if (m < 0 || m > d.M)
    return rcError("# (m) out of range\n    " + mtxt + " found where #, 0 <= # <= " + std::to_string(d.M) +
                       ", expected",
                   198);
  if (!esample.empty())
    return ojson(eval::engineError("Option `esample()` of `mi extract` is not implemented in this version of PIET",
                                   "unsupported_option"));
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi extract` of flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  if (s.datasetChanged && !clear) return rcError("no; dataset in memory has changed since last saved", 4);
  beginR(s);
  ojson err;
  if (!certifyProper(s, d, &err)) return failed(err);
  if (d.style == "wide") {
    if (m > 0)
      for (const auto& v : varying(d))
        if (!run(s, "replace " + v + " = _" + std::to_string(m) + "_" + v, &err)) return failed(err);
    for (int i = 1; i <= d.M; ++i)
      for (const auto& v : varying(d))
        if (!run(s, "drop _" + std::to_string(i) + "_" + v, &err)) return failed(err);
    if (!run(s, "drop _mi_miss", &err)) return failed(err);
  } else {
    if (d.style == "mlong" && m > 0 && !convertStyle(s, d, "flong", &err)) return failed(err);
    if (!run(s, "keep if _mi_m == " + std::to_string(m), &err) || !run(s, "sort _mi_id", &err) ||
        !run(s, "drop _mi_m _mi_id _mi_miss", &err))
      return failed(err);
  }
  if (!zapChars(s, &err)) return failed(err);
  return noOutput();
}

// ---------------------------------------------------------------------------
// mi misstable
// ---------------------------------------------------------------------------

ojson miMisstable(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto w = words(raw);
  const std::string sub = w.empty() ? std::string() : lower(w[0]);
  std::string cmd;
  if (abbrev(sub, "nested", 4)) cmd = "nested";
  else if (abbrev(sub, "patterns", 3)) cmd = "patterns";
  else if (abbrev(sub, "summarize", 3)) cmd = "summarize";
  else if (sub == "tree") cmd = "tree";
  else return rcError(sub.empty() ? "misstable subcommand not specified" : "misstable " + sub + " unrecognized", 198);
  std::string rest = raw.substr(raw.find(w[0]) + w[0].size());
  auto pc = splitComma(rest);
  int m = 0;
  bool exmiss = false, exok = false, nopreserve = false;
  std::string passOpts;
  for (const auto& o : parseOpts(pc.second)) {
    if (o.name == "m" && o.hasArg) m = std::atoi(o.arg.c_str());
    else if (o.name == "exmiss") exmiss = true;
    else if (o.name == "exok") exok = true;
    else if (abbrev(o.name, "nopreserve", 6)) nopreserve = true;
    else if (abbrev(o.name, "generate", 3)) return rcError("option generate() not allowed with mi misstable", 198);
    else passOpts += " " + o.name + (o.hasArg ? "(" + o.arg + ")" : "");
  }
  (void)nopreserve;
  if (m < 0 || m > d.M)
    return rcError("option m(#) out of range\n    M = " + std::to_string(d.M) + "; 0 <= # <= M required", 198);
  if (exok && exmiss) return rcError("options exmiss and exok may not be combined", 198);
  // the varlist may not name mi system or wide variables
  std::string pre = pc.first;
  std::string vpart = pre;
  for (const char* q : {" if ", " in "}) {
    const auto p = (" " + vpart).find(q);
    if (p != std::string::npos) vpart = (" " + vpart).substr(0, p);
  }
  std::vector<std::string> vars;
  ojson err;
  if (!unab(s, vpart, &vars, &err)) return failed(err);
  for (const auto& v : vars)
    if (isSystemVar(v) || isWideVar(v, d)) return rcError("varlist: may not specify mi variable " + v, 198);
  std::vector<ojson> out;
  if (cmd != "summarize" && !exmiss) passOpts += " exok";
  {
    Snapshot snap(s);
    if (!snap.ok()) return failed(snap.error());
    // the m-th data
    ojson e2;
    if (!certifyProper(s, d, &e2)) return failed(e2);
    if (d.style == "wide") {
      if (m > 0)
        for (const auto& v : varying(d))
          if (!run(s, "replace " + v + " = _" + std::to_string(m) + "_" + v, &e2)) return failed(e2);
      for (int i = 1; i <= d.M; ++i)
        for (const auto& v : varying(d))
          if (!run(s, "drop _" + std::to_string(i) + "_" + v, &e2)) return failed(e2);
      if (!run(s, "drop _mi_miss", &e2)) return failed(e2);
    } else {
      if (d.style == "mlong" && m > 0 && !convertStyle(s, d, "flong", &e2)) return failed(e2);
      if (!run(s, "keep if _mi_m == " + std::to_string(m), &e2) || !run(s, "sort _mi_id", &e2) ||
          !run(s, "drop _mi_m _mi_id _mi_miss", &e2))
        return failed(e2);
    }
    if (!zapChars(s, &e2)) return failed(e2);
    const std::string line = "misstable " + cmd + " " + trim(pre) +
                             (trim(passOpts).empty() ? "" : ", " + trim(passOpts));
    ojson blocks = piet::dispatch(line, s);
    if (auto fe = e3::firstError(blocks)) return *fe;
    if (blocks.is_array())
      for (auto& b : blocks)
        if (b.value("type", std::string()) != "echo") out.push_back(b);
  }
  return out.empty() ? noOutput() : okBlock(out);
}

// ---------------------------------------------------------------------------
// mi xeq / passive
// ---------------------------------------------------------------------------

namespace {

// The `numlist:` part and the commands after the colon. false when there is no colon.
bool splitColon(const std::string& raw, std::string* before, std::string* after) {
  bool q = false;
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '"') q = !q;
    if (!q && raw[i] == ':') {
      *before = trim(raw.substr(0, i));
      *after = trim(raw.substr(i + 1));
      return true;
    }
  }
  return false;
}

// The commands of `mi xeq ...: cmd [; cmd ...]`: split at each `;` outside
// simple ("...") and compound (`"..."') quotes; unbalanced quotes are r(198).
bool splitCommands(const std::string& text, std::vector<std::string>* out, ojson* err) {
  out->clear();
  std::string cur;
  bool simple = false;
  int compound = 0;
  const std::string t = trim(text);
  for (size_t i = 0; i < t.size(); ++i) {
    const char c1 = t[i], c2 = i + 1 < t.size() ? t[i + 1] : '\0';
    if (compound > 0) {
      if (c1 == '`' && c2 == '"') {
        cur += "`\"";
        ++compound;
        ++i;
      } else if (c1 == '"' && c2 == '\'') {
        cur += "\"'";
        --compound;
        ++i;
      } else {
        cur += c1;
      }
    } else if (simple) {
      cur += c1;
      if (c1 == '"') simple = false;
    } else if (c1 == '`' && c2 == '"') {
      cur += "`\"";
      ++compound;
      ++i;
    } else if (c1 == '"') {
      cur += c1;
      simple = true;
    } else if (c1 == ';') {
      out->push_back(trim(cur));
      cur.clear();
    } else {
      cur += c1;
    }
  }
  if (simple || compound > 0) {
    *err = rcError("quotes do not balance", 198);
    return false;
  }
  if (!cur.empty()) out->push_back(trim(cur));
  return true;
}

// A new temporary file name (the session's `tempfile` machinery).
bool tempPath(SessionState& s, std::string* out, ojson* err) {
  const std::string mac = "__mi_tmpfile";
  if (!run(s, "tempfile " + mac, err)) return false;
  const std::string* p = s.eval.locals.find(mac);
  if (p == nullptr) {
    *err = rcError("mi: could not create a temporary file", 603);
    return false;
  }
  *out = *p;
  s.eval.locals.erase(mac);
  return true;
}

// r() as the user's last command left it: the bookkeeping commands that rebuild
// the mi data afterwards (count, sort, ...) must not replace it ([MI] mi xeq
// returns what the last command returned).
struct RState {
  explicit RState(const eval::EvalSession& e)
      : values(e.rValues), hidden(e.rHidden), strings(e.rStrings), hiddenMacros(e.rHiddenMacros),
        matrices(e.rMatrices), hiddenMatrices(e.rHiddenMatrices), tableGen(e.rTableGen), tableEid(e.rTableEid),
        tableModel(e.rTableModel), tableRefusal(e.rTableRefusal), tableRefusalEid(e.rTableRefusalEid),
        tableRefusalGen(e.rTableRefusalGen), mark(e.rMarkAfterLastCommand), classCmd(e.rClassCmd),
        unposted(e.rUnposted), setUnknown(e.rClassSetUnknown), declaredCmd(e.rDeclaredCmd),
        declaredNames(e.rDeclaredNames) {}
  void put(eval::EvalSession& e) const {
    e.rValues = values;
    e.rHidden = hidden;
    e.rStrings = strings;
    e.rHiddenMacros = hiddenMacros;
    e.rMatrices = matrices;
    e.rHiddenMatrices = hiddenMatrices;
    e.rTableGen = tableGen;
    e.rTableEid = tableEid;
    e.rTableModel = tableModel;
    e.rTableRefusal = tableRefusal;
    e.rTableRefusalEid = tableRefusalEid;
    e.rTableRefusalGen = tableRefusalGen;
    e.rMarkAfterLastCommand = mark;
    e.rClassCmd = classCmd;
    e.rUnposted = unposted;
    e.rClassSetUnknown = setUnknown;
    e.rDeclaredCmd = declaredCmd;
    e.rDeclaredNames = declaredNames;
  }
  decltype(eval::EvalSession::rValues) values;
  decltype(eval::EvalSession::rHidden) hidden;
  decltype(eval::EvalSession::rStrings) strings;
  decltype(eval::EvalSession::rHiddenMacros) hiddenMacros;
  decltype(eval::EvalSession::rMatrices) matrices;
  decltype(eval::EvalSession::rHiddenMatrices) hiddenMatrices;
  decltype(eval::EvalSession::rTableGen) tableGen;
  decltype(eval::EvalSession::rTableEid) tableEid;
  decltype(eval::EvalSession::rTableModel) tableModel;
  decltype(eval::EvalSession::rTableRefusal) tableRefusal;
  decltype(eval::EvalSession::rTableRefusalEid) tableRefusalEid;
  decltype(eval::EvalSession::rTableRefusalGen) tableRefusalGen;
  decltype(eval::EvalSession::rMarkAfterLastCommand) mark;
  decltype(eval::EvalSession::rClassCmd) classCmd;
  decltype(eval::EvalSession::rUnposted) unposted;
  decltype(eval::EvalSession::rClassSetUnknown) setUnknown;
  decltype(eval::EvalSession::rDeclaredCmd) declaredCmd;
  decltype(eval::EvalSession::rDeclaredNames) declaredNames;
};

std::vector<std::string> varNames(SessionState& s) {
  std::vector<std::string> out;
  if (Datastore* ds = s.datastore())
    for (const auto& v : ds->names())
      if (!isHiddenColumn(v)) out.push_back(v);
  return out;
}

void appendBlocks(const ojson& blocks, std::vector<ojson>* out) {
  if (blocks.is_array()) {
    for (const auto& b : blocks)
      if (b.value("type", std::string()) != "echo") out->push_back(b);
  } else if (blocks.is_object()) {
    out->push_back(blocks);
  }
}

}  // namespace

ojson miXeq(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  std::string nl, cmds;
  if (!splitColon(raw, &nl, &cmds))
    return rcError("colon missing\n    syntax is    mi xeq [numlist]: ...", 198);
  std::vector<int> ms;
  if (!nl.empty()) {
    // numlist, integer, 0 <= m <= M, sorted; a repeated m is r(198)
    std::vector<std::string> el;
    if (!loops::expandNumlist(nl, &el)) return rcError("invalid numlist", 121);
    for (const auto& t : el) {
      const double v = std::atof(t.c_str());
      if (v != std::floor(v)) return rcError("invalid numlist has noninteger elements", 126);
      if (v < 0 || v > d.M) return rcError("invalid numlist has elements outside of allowed range", 125);
      ms.push_back(static_cast<int>(v));
    }
    std::sort(ms.begin(), ms.end());
    for (size_t i = 1; i < ms.size(); ++i)
      if (ms[i] == ms[i - 1]) return rcError("repeated m values not allowed", 198);
  } else {
    for (int m = 0; m <= d.M; ++m) ms.push_back(m);
  }
  std::vector<std::string> list;
  {
    ojson perr;
    if (!splitCommands(cmds, &list, &perr)) return perr;
  }
  for (const auto& c : list) {
    const std::string w = lower(words(c).empty() ? std::string() : words(c)[0]);
    const char* banned[] = {"append", "merge", "expand", "reshape", "stsplit", "stjoin", "svyset", "xtset",
                            "tsset", "tset", "stset", "streset", "st", "collapse", "contract", "statsby"};
    for (const char* b : banned) {
      const std::string bs(b);
      const bool hit = (bs == "append" || bs == "merge") ? abbrev(w, bs, 3) : w == bs;
      if (hit) return rcError("mi xeq may not be used with " + bs, 119);
    }
  }
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi xeq` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  // Each m's data are put in memory on their own (the imputation's variables
  // and _mi_id; m=0 also _mi_miss) and the commands run on them; whatever they
  // change is kept: the m's are put back together, variables the m=0 data no
  // longer have are dropped from every m and variables only m=0 gained are
  // carried into the other m's from m=0, an observation dropped in any m is
  // dropped in all, and the data are made proper again ([MI] mi xeq, [MI] mi update).
  std::vector<ojson> out;
  ojson err;
  Snapshot snap(s);
  if (!snap.ok()) return failed(snap.error());
  if (!certifyProper(s, d, &err)) return failed(err);
  Decl f = d;
  if (!convertStyle(s, f, "flong", &err)) return failed(err);
  std::vector<std::string> parts(static_cast<size_t>(f.M) + 1);
  std::vector<std::vector<std::string>> partVars(parts.size());
  bool changed = false;
  std::optional<RState> lastR;
  {
    Snapshot whole(s);  // the flong data, put back for each m
    if (!whole.ok()) return failed(whole.error());
    for (int m = 0; m <= f.M; ++m) {
      if (m > 0 && !whole.restoreKeep(&err)) return failed(err);
      const std::string mstr = std::to_string(m);
      if (!run(s, "keep if _mi_m == " + mstr, &err) || !run(s, "sort _mi_id", &err) ||
          !run(s, std::string("drop _mi_m") + (m > 0 ? " _mi_miss" : ""), &err) || !zapChars(s, &err))
        return failed(err);
      if (std::find(ms.begin(), ms.end(), m) != ms.end()) {
        out.push_back(displayBlock("\n" + std::string("m=" + mstr + " data:")));
        s.datasetChanged = false;
        for (const auto& c : list) {
          out.push_back(displayBlock("-> " + c));
          ojson blocks = piet::dispatch(c, s);
          if (auto fe = e3::firstError(blocks)) return *fe;
          appendBlocks(blocks, &out);
        }
        changed = changed || s.datasetChanged;
        lastR.emplace(s.eval);
      }
      if (!hasVar(s, "_mi_id") || countIf(s, "_mi_id >= .", &err) != 0)
        return ojson(eval::engineError("`mi xeq` commands that add observations or drop _mi_id are not implemented "
                                       "in this version of PIET",
                                       "unsupported_command"));
      partVars[static_cast<size_t>(m)] = varNames(s);
      if (!tempPath(s, &parts[static_cast<size_t>(m)], &err) ||
          !run(s, "generate int _mi_m = " + mstr, &err) ||
          !run(s, "save \"" + parts[static_cast<size_t>(m)] + "\", replace", &err))
        return failed(err);
    }
  }
  if (!changed) {
    // nothing changed: the data stay exactly as they were (snap restores them)
    if (lastR) lastR->put(s.eval);
    return okBlock(out);
  }
  if (!run(s, "use \"" + parts[0] + "\", clear", &err)) return failed(err);
  for (size_t m = 1; m < parts.size(); ++m)
    if (!run(s, "append using \"" + parts[m] + "\"", &err)) return failed(err);
  const auto& v0 = partVars[0];
  // variables m=0 does not have go
  for (const auto& v : varNames(s))
    if (!contains(v0, v) && v != "_mi_m" && !run(s, "drop " + v, &err)) return failed(err);
  // an observation one m dropped is dropped in every m
  if (!run(s, "sort _mi_id _mi_m", &err) ||
      !run(s, "by _mi_id: drop if _N < " + std::to_string(f.M + 1), &err))
    return failed(err);
  // variables only m=0 has (made or kept there, dropped elsewhere) take m=0's values
  for (size_t m = 1; m < parts.size(); ++m)
    for (const auto& v : v0)
      if (!contains(partVars[m], v) && v != "_mi_miss" && v != "_mi_id" &&
          !run(s, "by _mi_id: replace " + v + " = " + v + "[1] if _mi_m == " + std::to_string(m), &err))
        return failed(err);
  // registrations of variables that no longer exist lapse
  auto keepExisting = [&](std::vector<std::string>& vs) {
    vs.erase(std::remove_if(vs.begin(), vs.end(), [&](const std::string& v) { return !contains(v0, v); }), vs.end());
  };
  keepExisting(f.ivars);
  keepExisting(f.pvars);
  keepExisting(f.rvars);
  if (!run(s, "order _mi_miss _mi_m _mi_id, last", &err) || !run(s, "sort _mi_m _mi_id", &err)) return failed(err);
  f.style = "flong";
  f.N = countIf(s, "_mi_m == 0", &err);
  if (f.N < 0 || !writeDecl(s, f, &err) || !certifyProper(s, f, &err) || !convertStyle(s, f, d.style, &err))
    return failed(err);
  snap.keep();
  if (lastR) lastR->put(s.eval);
  return okBlock(out);
}

ojson miPassive(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  // mi passive [, noupdate nopreserve]: [by varlist [(varlist)]:] generate|egen|replace ...
  std::string pre, cmd;
  if (!splitColon(raw, &pre, &cmd))
    return rcError("invalid syntax; colon missing\n    syntax is mi passive: ... or  mi passive, options: ...", 198);
  bool noupdate = false, nopreserve = false;
  if (!trim(pre).empty()) {
    const std::string p = trim(pre);
    if (p[0] != ',') return rcError("invalid syntax", 198);
    const bool longStyle = d.style == "mlong" || d.style == "flong";
    for (const auto& o : parseOpts(p.substr(1))) {
      if (!o.hasArg && abbrev(o.name, "noupdate", 4)) noupdate = true;
      else if (!o.hasArg && o.name == "nopreserve") nopreserve = true;
      else if (!o.hasArg && longStyle && o.name == "nolongnameschk") {
      } else {
        return notAllowed(o.name);
      }
    }
  }
  // the by prefix: by left [(right)]: -- the data are sorted by left right for each m
  std::string byprefix, sortvars;
  {
    const auto w = words(cmd);
    if (!w.empty() && w[0] == "by") {
      std::string bypart, rest;
      if (!splitColon(trim(cmd).substr(2), &bypart, &rest)) return rcError("by prefix not followed by colon", 198);
      const auto paren = bypart.find('(');
      std::string left = paren == std::string::npos ? bypart : bypart.substr(0, paren);
      std::string right;
      if (paren != std::string::npos) {
        const auto close = bypart.find(')', paren);
        right = bypart.substr(paren + 1, close == std::string::npos ? std::string::npos : close - paren - 1);
      }
      std::vector<std::string> lv, rv;
      ojson uerr;
      if (trim(left).empty()) return rcError("varlist required", 100);
      if (!unab(s, left, &lv, &uerr)) return uerr;
      if (!unab(s, right, &rv, &uerr)) return uerr;
      byprefix = "by " + joinWords(lv) + (rv.empty() ? "" : " (" + joinWords(rv) + ")") + ":";
      sortvars = joinWords(lv) + (rv.empty() ? "" : " " + joinWords(rv));
      cmd = rest;
    }
  }
  // the command: tokens split at blanks and at , = ( )
  size_t pos = 0;
  auto nextTok = [&](size_t* at) {
    size_t i = *at;
    while (i < cmd.size() && cmd[i] == ' ') ++i;
    if (i >= cmd.size()) {
      *at = i;
      return std::string();
    }
    if (std::string(",=()").find(cmd[i]) != std::string::npos) {
      *at = i + 1;
      return std::string(1, cmd[i]);
    }
    size_t j = i;
    while (j < cmd.size() && std::string(" ,=()").find(cmd[j]) == std::string::npos) ++j;
    *at = j;
    return cmd.substr(i, j - i);
  };
  const std::string verb = nextTok(&pos);
  if (verb.empty()) return rcError("invalid syntax", 198);
  const bool isGen = abbrev(verb, "generate", 1);
  const bool isEgen = verb == "egen";
  const bool isReplace = verb == "replace";
  if (!isGen && !isEgen && !isReplace)
    return rcError(verb + " invalid mi passive subcommand\n    valid are generate, egen, and replace", 198);
  std::string stype;
  {
    size_t at = pos;
    const std::string t = nextTok(&at);
    const bool numeric = t == "byte" || t == "int" || t == "long" || t == "float" || t == "double";
    bool str = t == "str" || t == "strL";
    if (!str && t.size() > 3 && t.compare(0, 3, "str") == 0)
      str = std::all_of(t.begin() + 3, t.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
    if (numeric || str) {
      if (isReplace) return rcError("mi replace " + t + " ... invalid\n    storage type not allowed", 198);
      if (str) return rcError("passive variables must be numeric", 198);
      stype = t;
      pos = at;
    }
  }
  std::string varname = nextTok(&pos);
  {
    const bool okName = !varname.empty() && varname.size() <= 32 &&
                        (std::isalpha(static_cast<unsigned char>(varname[0])) || varname[0] == '_') &&
                        std::all_of(varname.begin(), varname.end(), [](char c) {
                          return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                        });
    if (!okName) return rcError("'" + varname + "' invalid name", 198);
  }
  if (isReplace) {
    std::vector<std::string> one;
    ojson uerr;
    if (!unab(s, varname, &one, &uerr)) return uerr;
    varname = one.empty() ? varname : one[0];
    if (!contains(d.pvars, varname)) return rcError("existing variable " + varname + " not passive", 111);
  } else if (hasVar(s, varname)) {
    return rcError("variable " + varname + " already defined", 110);
  }
  const std::string rest = cmd.substr(pos);
  {
    size_t at = pos;
    if (nextTok(&at) != "=") return rcError("invalid syntax", 198);
    if (isEgen) {
      const std::string fn = nextTok(&at);
      if (fn.empty() || !(std::isalpha(static_cast<unsigned char>(fn[0])) || fn[0] == '_'))
        return rcError("unknown egen function " + fn + "()", 198);
      if (nextTok(&at) != "(") return rcError("invalid syntax", 198);
    }
  }
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi passive` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  const std::string style = d.style;
  ojson err;
  // the data in memory come back as they were if anything fails (unless nopreserve)
  std::optional<Snapshot> snap;
  if (!nopreserve) {
    snap.emplace(s);
    if (!snap->ok()) return failed(snap->error());
  }
  if (style != "wide" && !noupdate && !certifyProper(s, d, &err)) return failed(err);
  std::vector<ojson> out;
  const std::string tmp = "__mi_passive_new";
  auto fullCmd = [&](bool toTmp) {
    return (byprefix.empty() ? std::string() : byprefix + " ") + verb + (stype.empty() ? "" : " " + stype) + " " +
           (toTmp ? tmp : varname) + " " + rest;
  };
  if (style == "flong") {
    // each m on its own: its observations alone in memory, the command as typed
    std::vector<std::string> parts(static_cast<size_t>(d.M) + 1);
    {
      Snapshot whole(s);
      if (!whole.ok()) return failed(whole.error());
      for (int m = 0; m <= d.M; ++m) {
        if (m > 0 && !whole.restoreKeep(&err)) return failed(err);
        out.push_back(displayBlock("m=" + std::to_string(m) + ":"));
        if (!run(s, "keep if _mi_m == " + std::to_string(m), &err)) return failed(err);
        if (!sortvars.empty() && !run(s, "sort " + sortvars, &err)) return failed(err);
        ojson bm = piet::dispatch(fullCmd(false), s);
        if (auto fe = e3::firstError(bm)) return *fe;
        appendBlocks(bm, &out);
        if (!tempPath(s, &parts[static_cast<size_t>(m)], &err) ||
            !run(s, "save \"" + parts[static_cast<size_t>(m)] + "\", replace", &err))
          return failed(err);
      }
    }
    if (!run(s, "use \"" + parts[0] + "\", clear", &err)) return failed(err);
    for (size_t m = 1; m < parts.size(); ++m)
      if (!run(s, "append using \"" + parts[m] + "\"", &err)) return failed(err);
    if (!isReplace) d.pvars.push_back(varname);
    if (!run(s, "sort _mi_m _mi_id", &err) || !writeDecl(s, d, &err)) return failed(err);
    if (snap) snap->keep();
    return okBlock(out);
  }
  // wide (mlong goes through wide): the passive variable is made and registered
  // first, then the command runs on m=0 and on each m with that m's imputed and
  // passive values swapped into place
  if (style == "mlong" && !convertStyle(s, d, "wide", &err)) return failed(err);
  if (!isReplace) {
    if (!run(s, "generate " + (stype.empty() ? std::string() : stype + " ") + varname + " = .", &err) ||
        !run(s, "mi register passive " + varname, &err))
      return failed(err);
    if (auto nd = readDecl(s)) d = *nd;
  }
  const auto vars = varying(d);
  auto swap = [&](int m) {
    const std::string ms = std::to_string(m);
    for (const auto& v : vars)
      if (!run(s, "rename " + v + " __mi_swap", &err) || !run(s, "rename _" + ms + "_" + v + " " + v, &err) ||
          !run(s, "rename __mi_swap _" + ms + "_" + v, &err))
        return false;
    return true;
  };
  for (int m = 0; m <= d.M; ++m) {
    if (m > 0 && !swap(m)) return failed(err);
    if (!sortvars.empty() && !run(s, "sort " + sortvars, &err)) return failed(err);
    out.push_back(displayBlock("m=" + std::to_string(m) + ":"));
    ojson bm = piet::dispatch(fullCmd(!isReplace), s);
    if (auto fe = e3::firstError(bm)) return *fe;
    appendBlocks(bm, &out);
    if (!isReplace && (!run(s, "drop " + varname, &err) || !run(s, "rename " + tmp + " " + varname, &err)))
      return failed(err);
    if (m > 0 && !swap(m)) return failed(err);
  }
  // a new passive variable ends up last, after its _<m>_ copies (each run makes it anew)
  if (!isReplace && !run(s, "order " + varname + ", last", &err)) return failed(err);
  if (style == "mlong" && !convertStyle(s, d, "mlong", &err)) return failed(err);
  if (snap) snap->keep();
  return okBlock(out);
}

// ---------------------------------------------------------------------------
// mi varying
// ---------------------------------------------------------------------------

ojson miVarying(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto pc = splitComma(raw);
  for (const auto& o : parseOpts(pc.second))
    if (!abbrev(o.name, "noupdate", 4) && !abbrev(o.name, "unregistered", 5)) return notAllowed(o.name);
  ojson err;
  if (!certifyProper(s, d, &err)) return failed(err);
  beginR(s);
  if (!trim(pc.first).empty())
    return ojson(eval::engineError("`mi varying varlist` is not implemented in this version of PIET",
                                   "unsupported_command"));
  bool unregOnly = false;
  for (const auto& o : parseOpts(pc.second))
    if (abbrev(o.name, "unregistered", 5)) unregOnly = true;
  // Unregistered variables: everything not registered and not a system or wide variable.
  std::vector<std::string> uvars;
  if (Datastore* ds = s.datastore())
    for (const auto& v : ds->names())
      if (!isHiddenColumn(v) && !isSystemVar(v) && !isWideVar(v, d) && !contains(d.ivars, v) &&
          !contains(d.pvars, v) && !contains(d.rvars, v))
        uvars.push_back(v);
  // Each variable is compared, in every m>0, with its m=0 value: `diffs` counts
  // the differing m>0 values, `diffsC` those in complete observations,
  // `diffsCNonMiss` those of them whose m=0 value is not system missing.
  struct Cmp {
    long long diffs = 0, diffsC = 0, diffsCNonMiss = 0;
  };
  std::map<std::string, Cmp> cmp;
  long long nInc = 0;
  if (d.M > 0 && d.style != "flongsep") {
    Snapshot snap(s);
    if (!snap.ok()) return failed(snap.error());
    Decl w = d;
    if (!convertStyle(s, w, "flong", &err) || !run(s, "sort _mi_id _mi_m", &err) ||
        !run(s, "by _mi_id: generate byte __mi_c = _mi_miss[1] == 0", &err))
      return failed(err);
    nInc = countIf(s, "_mi_m == 0 & _mi_miss == 1", &err);
    std::vector<std::string> all = d.ivars;
    all.insert(all.end(), d.pvars.begin(), d.pvars.end());
    all.insert(all.end(), uvars.begin(), uvars.end());
    for (const auto& v : all) {
      // a string variable is compared through its codes (equal text, equal code; "" missing)
      const bool str = !isNumericVar(s, v);
      const std::string x = str ? "__mi_e" : v;
      if (str && !run(s, "encode " + v + ", generate(__mi_e)", &err)) return failed(err);
      if (!run(s, "by _mi_id: generate byte __mi_d = (" + x + " != " + x + "[1]) & _mi_m > 0", &err) ||
          !run(s, "by _mi_id: generate byte __mi_n = " + x + "[1] != .", &err) ||
          (str && !run(s, "drop __mi_e", &err)))
        return failed(err);
      Cmp c;
      c.diffs = countIf(s, "__mi_d", &err);
      c.diffsC = countIf(s, "__mi_d & __mi_c", &err);
      c.diffsCNonMiss = countIf(s, "__mi_d & __mi_c & __mi_n", &err);
      if (c.diffs < 0 || c.diffsC < 0 || c.diffsCNonMiss < 0 || !run(s, "drop __mi_d __mi_n", &err))
        return failed(err);
      cmp[v] = c;
    }
  }
  beginR(s);
  int cnt = 0;
  std::ostringstream o;
  auto msg = [&](const std::string& lhs, const std::vector<std::string>& list) {
    if (cnt == 0) o << "\n             Possible problem   Variable names\n  " << std::string(78, '-') << "\n";
    ++cnt;
    std::string head = std::string(lhs.size() < 29 ? 29 - lhs.size() : 0, ' ') + lhs + ":";
    if (head.size() < 31) head += std::string(31 - head.size(), ' ');
    o << head << " " << (list.empty() ? "(none)" : joinWords(list)) << "\n";
  };
  if (d.M > 0 && d.style != "flongsep") {
    if (!unregOnly && (!d.ivars.empty() || !d.pvars.empty()) && nInc > 0) {
      std::vector<std::string> ni, np;
      for (const auto& v : d.ivars)
        if (cmp[v].diffs == 0) ni.push_back(v);
      for (const auto& v : d.pvars)
        if (cmp[v].diffs == 0) np.push_back(v);
      msg("imputed nonvarying", ni);
      msg("passive nonvarying", np);
      if (!ni.empty()) s.eval.rStrings.set("ivars", joinWords(ni));
      if (!np.empty()) s.eval.rStrings.set("pvars", joinWords(np));
    }
    if (!uvars.empty() && d.style == "mlong" && nInc > 0) {
      std::vector<std::string> v1;
      for (const auto& v : uvars)
        if (cmp[v].diffs > 0) v1.push_back(v);
      msg("unregistered varying", v1);
      if (!v1.empty()) s.eval.rStrings.set("uvars_v", joinWords(v1));
    } else if (!uvars.empty() && d.style == "flong") {
      std::vector<std::string> v1, sv, ss;
      for (const auto& v : uvars) {
        const Cmp& c = cmp[v];
        if (c.diffs == 0) continue;
        if (c.diffsC == 0) v1.push_back(v);
        else if (c.diffsCNonMiss == 0) sv.push_back(v);
        else ss.push_back(v);
      }
      msg("unregistered varying", v1);
      msg("*unregistered super/varying", sv);
      msg("unregistered super varying", ss);
      if (!v1.empty()) s.eval.rStrings.set("uvars_v", joinWords(v1));
      if (!sv.empty()) s.eval.rStrings.set("uvars_s_v", joinWords(sv));
      if (!ss.empty()) s.eval.rStrings.set("uvars_s_s", joinWords(ss));
    }
  }
  if (cnt == 0) return displayBlock("  (no problems found)");
  o << "  " << std::string(78, '-');
  if (d.style == "flong")
    o << "\n  * super/varying means super varying but would be varying if registered as imputed; variables "
         "vary only where equal to soft missing in m=0.";
  return displayBlock(o.str());
}

// ---------------------------------------------------------------------------
// mi reshape
// ---------------------------------------------------------------------------

ojson miReshape(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  const auto pc = splitComma(raw);
  const auto w = words(pc.first);
  if (w.empty() || (w[0] != "long" && w[0] != "wide")) return rcError("invalid syntax", 198);
  bool haveI = false, haveJ = false;
  for (const auto& o : parseOpts(pc.second)) {
    if (o.name == "i" && o.hasArg) haveI = true;
    else if (o.name == "j" && o.hasArg) haveJ = true;
  }
  if (!haveI) return rcError("option i() required", 198);
  if (!haveJ) return rcError("option j() required", 198);
  return ojson(eval::engineError("`mi reshape` is not implemented in this version of PIET",
                                 "unsupported_command"));
}

}  // namespace piet::handlers::mi
