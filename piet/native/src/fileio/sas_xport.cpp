// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// SAS transport files ([D] import sasxport5, [D] import sasxport8) and the
// dBase pair ([D] import dbase): `export sasxport5|sasxport8`, `import
// sasxport5|sasxport8`, `import dbase` and `export dbase`'s checks.
//
// The transport layout is SAS's: 80-byte header records, one 140-byte
// "namestr" per variable, then fixed-width observations, numbers as 8-byte
// IBM System/360 hexadecimal floats and text blank padded, the file padded
// with blanks to a multiple of 80. What StataBE 19.5 puts in each field was
// read from the files it wrote for the vs-stata bank (cells 471921aa5ab6144b,
// 3835c544dd9d6630 for version 5; 96fdf40daed36a8a, 3bbcfb589b516e28,
// 43ac9f00196fc47c for version 8):
//   version 5  names upper-cased, at most 8 characters (longer ones r(110),
//              or cut to 8 under `rename`), strings at most 200 bytes
//              (r(459)), every number BEST12, MMDDYY10 when %td, or its value
//              label's name, the value labels in a second transport file,
//              formats.xpf; the dataset is named after the file. Read back,
//              numbers are double %10.0g (%td under a SAS date format),
//              strings keep their width, names are lower-cased, and nothing is
//              compressed. The rest of the manual's rules for the format
//              (Technical appendix A2: names unique ignoring case, value
//              labels not named after SAS formats, |values| below 9.046e+74,
//              no trailing blanks) are kept as it states them.
//   version 8  names and case kept (the first 8 characters in the classic
//              field, all of it in the extension), the data label kept, the
//              dataset named DATASET, formats BEST (%g), D (%f and comma %g),
//              E (%e), DATE (%td, written as milliseconds) and DATETIME (%tc),
//              labels past 40 characters in SAS's LABELV8 section; read back
//              the data are compressed and the formats become %10.0g, %15.4g,
//              %15.4e, %td and %tc.
// A file may hold several members; a reader takes the first (or, version 5,
// the one member() names) and stops where the next one begins.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "data/missing.h"
#include "datamgmt/data_io_internal.h"
#include "dbase.h"
#include "dta_table.h"
#include "io/win_compat.h"
#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/pyvalue.h"
#include "piet/handlers/io.h"
#include "piet/inrange_filter.h"
#include "piet/serset.h"
#include "piet/session_state.h"
#include "piet/user_paths.h"

namespace piet::handlers {

using namespace data_io_detail;

namespace {

ojson rcError(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

ojson shown(const std::string& text) {
  ojson b;
  b["type"] = "display";
  b["text"] = text;
  return b;
}

bool flag(const std::vector<std::pair<std::string, eval::OptValue>>& opts, const char* name) {
  for (const auto& [k, v] : opts)
    if (k == name && (!v.isBool || v.boolValue)) return true;
  return false;
}

std::optional<std::string> optText(const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                                   const char* name) {
  for (const auto& [k, v] : opts)
    if (k == name && !v.isBool) return trim(v.strValue);
  return std::nullopt;
}

std::string upper(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}
std::string lowerText(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string padTo(std::string s, size_t n) {
  s.resize(n, ' ');
  return s;
}

std::string trimRight(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
  return s;
}

void be16(std::string& o, int v) {
  o.push_back(static_cast<char>((v >> 8) & 0xff));
  o.push_back(static_cast<char>(v & 0xff));
}
void be32(std::string& o, long v) {
  for (int i = 3; i >= 0; --i) o.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
int rd16(const std::string& b, size_t at) {
  return static_cast<int16_t>((static_cast<unsigned char>(b[at]) << 8) |
                              static_cast<unsigned char>(b[at + 1]));
}
long rd32(const std::string& b, size_t at) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v = (v << 8) | static_cast<unsigned char>(b[at + static_cast<size_t>(i)]);
  return static_cast<int32_t>(v);
}

// A double as an IBM hexadecimal float: sign, a base-16 exponent biased by 64,
// a 56-bit fraction in [1/16, 1). A finite double below 16^63 in magnitude
// converts exactly, one below 16^-65 is written as 0; the exporters refuse a
// larger one before anything is written (ibmRepresentable).
bool ibmRepresentable(double v) { return std::isnan(v) || std::fabs(v) < std::ldexp(1.0, 252); }

std::string ibmOf(double v) {
  std::string out(8, '\0');
  if (std::isnan(v)) {
    // Every missing value is written as SAS's `.`, .a to .z included (bank
    // 3bbcfb589b516e28: the sink's .a cell is 0x2E then zeros).
    out[0] = '.';
    return out;
  }
  if (v == 0.0) return out;
  uint64_t bits = 0;
  std::memcpy(&bits, &v, 8);
  const bool negative = (bits >> 63) != 0;
  const int e = static_cast<int>((bits >> 52) & 0x7ff);
  uint64_t m = bits & 0xfffffffffffffull;
  int e2 = 0;  // v = (m / 2^53) * 2^e2, m / 2^53 in [1/2, 1)
  if (e == 0) {  // subnormal: far below IBM's range
    return out;
  }
  m |= 1ull << 52;
  e2 = e - 1022;
  int e16 = (e2 >= 0) ? (e2 + 3) / 4 : -((-e2) / 4);
  int shift = 4 * e16 - e2;  // 0..3
  if (shift < 0) { ++e16; shift += 4; }
  const uint64_t frac = (m << 3) >> shift;  // 56 bits
  const int exponent = e16 + 64;
  if (exponent < 0) return out;
  if (exponent > 127) throw std::range_error("a number past 16^63 reached the IBM converter");
  out[0] = static_cast<char>((negative ? 0x80 : 0) | exponent);
  for (int i = 0; i < 7; ++i) out[1 + static_cast<size_t>(i)] = static_cast<char>((frac >> (8 * (6 - i))) & 0xff);
  return out;
}

double doubleOfIbm(const std::string& b, size_t at, size_t len) {
  unsigned char c[8] = {};
  for (size_t i = 0; i < std::min<size_t>(len, 8); ++i) c[i] = static_cast<unsigned char>(b[at + i]);
  bool restZero = true;
  for (int i = 1; i < 8; ++i) restZero = restZero && c[i] == 0;
  if (restZero) {
    if (c[0] == 0 || c[0] == 0x80) return 0.0;
    if (c[0] == '.' || c[0] == '_') return cecon::stata_missing(0);
    if (c[0] >= 'A' && c[0] <= 'Z') return cecon::stata_missing(c[0] - 'A' + 1);
  }
  uint64_t frac = 0;
  for (int i = 1; i < 8; ++i) frac = (frac << 8) | c[i];
  const int exponent = (c[0] & 0x7f) - 64;
  const double v = std::ldexp(static_cast<double>(frac), 4 * exponent - 56);
  return (c[0] & 0x80) ? -v : v;
}

std::string sasStamp() {
  static const char* kMon[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                               "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
  const std::time_t now = std::time(nullptr);
  std::tm t{};
#if defined(_WIN32)
  localtime_s(&t, &now);
#else
  localtime_r(&now, &t);
#endif
  char buf[32];
  std::snprintf(buf, sizeof buf, "%02d%s%02d:%02d:%02d:%02d", t.tm_mday, kMon[t.tm_mon],
                t.tm_year % 100, t.tm_hour, t.tm_min, t.tm_sec);
  return buf;
}

const char* kLibrary5 = "HEADER RECORD*******LIBRARY HEADER RECORD!!!!!!!000000000000000000000000000000  ";
const char* kMember5 = "HEADER RECORD*******MEMBER  HEADER RECORD!!!!!!!000000000000000001600000000140  ";
const char* kDescriptor5 = "HEADER RECORD*******DSCRPTR HEADER RECORD!!!!!!!000000000000000000000000000000  ";
const char* kObs5 = "HEADER RECORD*******OBS     HEADER RECORD!!!!!!!000000000000000000000000000000  ";
const char* kLibrary8 = "HEADER RECORD*******LIBV8   HEADER RECORD!!!!!!!000000000000000000000000000000  ";
const char* kMember8 = "HEADER RECORD*******MEMBV8  HEADER RECORD!!!!!!!000000000000000001600000000140  ";
const char* kDescriptor8 = "HEADER RECORD*******DSCPTV8 HEADER RECORD!!!!!!!000000000000000000000000000000  ";
const char* kObs8 = "HEADER RECORD*******OBSV8   HEADER RECORD!!!!!!!000000000000000000000000000000  ";

void padRecord(std::string& o) {
  if (o.size() % 80) o.append(80 - o.size() % 80, ' ');
}

// One variable as written.
struct XVar {
  std::string name;     // the dataset's
  std::string outName;  // the file's
  bool isString = false;
  size_t width = 8;  // bytes in an observation
  std::string format;  // Stata display format
  std::string label;
  std::string valueLabel;
  std::vector<double> num;
  std::vector<std::string> str;
};

struct XField {
  std::string form;
  int nfl = 0, nfd = 0, nfj = 0;
};

std::string namestr(const XVar& v, int varno, long position, const XField& f, bool v8) {
  std::string n;
  be16(n, v.isString ? 2 : 1);
  be16(n, 0);
  be16(n, static_cast<int>(v.width));
  be16(n, varno);
  n += padTo(v8 ? v.outName.substr(0, 8) : v.outName, 8);
  n += padTo(v.label.substr(0, 40), 40);
  n += padTo(f.form, 8);
  be16(n, f.nfl);
  be16(n, f.nfd);
  be16(n, f.nfj);
  if (v8) {
    n.append(2, '\0');
    n += padTo(f.form, 8);
    be16(n, f.nfl);
    be16(n, 0);
  } else {
    n.append(2, ' ');
    n += padTo("", 8);
    be16(n, 0);
    be16(n, 0);
  }
  be32(n, position);
  std::string rest(52, '\0');
  if (v8) {
    const std::string longName = padTo(v.outName, 32);
    std::memcpy(&rest[0], longName.data(), 32);
    rest[32] = static_cast<char>((v.label.size() >> 8) & 0xff);
    rest[33] = static_cast<char>(v.label.size() & 0xff);
  }
  n += rest;
  return n;
}

// The transport bytes of one member.
std::string transportFile(const std::vector<XVar>& vars, size_t nObs, const std::string& member,
                          const std::string& dataLabel, bool v8,
                          const std::vector<XField>& fields) {
  const std::string stamp = sasStamp();
  std::string o;
  o += v8 ? kLibrary8 : kLibrary5;
  o += padTo("SAS     SAS     SASLIB  6.06    bsd4.2", 64) + stamp;
  o += padTo(stamp, 80);
  o += v8 ? kMember8 : kMember5;
  o += v8 ? kDescriptor8 : kDescriptor5;
  if (v8)
    o += "SAS     " + padTo(member, 32) + "SASDATA 6.06    bsd4.2  " + stamp;
  else
    o += "SAS     " + padTo(member, 8) + "SASDATA 6.06    bsd4.2  " + std::string(24, ' ') + stamp;
  o += stamp + std::string(16, ' ') + padTo(v8 ? dataLabel.substr(0, 40) : std::string(), 40) +
       std::string(8, ' ');
  {
    char count[8];
    std::snprintf(count, sizeof count, "%04zu", vars.size());
    o += std::string(v8 ? "HEADER RECORD*******NAMSTV8 HEADER RECORD!!!!!!!000000"
                        : "HEADER RECORD*******NAMESTR HEADER RECORD!!!!!!!000000") +
         count + "00000000000000000000  ";
  }
  long position = 0;
  for (size_t i = 0; i < vars.size(); ++i) {
    o += namestr(vars[i], static_cast<int>(i + 1), position, fields[i], v8);
    position += static_cast<long>(vars[i].width);
  }
  padRecord(o);
  if (v8) {
    // Labels past 40 characters: SAS's version 8 label section, a LABELV8
    // header with the count, then per variable its number, name length and
    // label length (big-endian 16-bit) followed by the name and the label.
    std::string labels;
    size_t count = 0;
    for (size_t i = 0; i < vars.size(); ++i) {
      if (vars[i].label.size() <= 40) continue;
      ++count;
      be16(labels, static_cast<int>(i + 1));
      be16(labels, static_cast<int>(vars[i].outName.size()));
      be16(labels, static_cast<int>(vars[i].label.size()));
      labels += vars[i].outName + vars[i].label;
    }
    if (count > 0) {
      o += padTo("HEADER RECORD*******LABELV8 HEADER RECORD!!!!!!!" + std::to_string(count), 80);
      o += labels;
      padRecord(o);
    }
  }
  o += v8 ? kObs8 : kObs5;
  for (size_t r = 0; r < nObs; ++r) {
    for (const XVar& v : vars) {
      if (v.isString) o += padTo(v.str[r], v.width);
      else o += ibmOf(v.num[r]);
    }
  }
  padRecord(o);
  return o;
}

bool writeBytes(const std::string& path, const std::string& bytes) {
  std::ofstream f(cecon::to_native_path(path), std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  return static_cast<bool>(f);
}

std::string dirOf(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

std::string stemOf(const std::string& path) {
  std::string base = path.substr(path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1);
  const size_t dot = base.find_last_of('.');
  return dot == std::string::npos ? base : base.substr(0, dot);
}

// The variables (names, types, formats, labels, values) of the data in
// memory, rows through [if] [in].
std::optional<ojson> gather(SessionState& session, const std::vector<std::string>& varlist,
                            const std::optional<std::string>& ifExpr,
                            const std::optional<std::string>& inRange, const std::string& verb,
                            std::vector<XVar>* out, size_t* nObs) {
  if (!session.hasData() || session.datastore() == nullptr) return ojson(eval::noDataLoaded());
  Datastore* base = session.datastore();
  std::vector<std::string> names = varlist;
  if (names.empty())
    for (const auto& nm : base->names())
      if (!isHiddenColumn(nm)) names.push_back(nm);
  for (const auto& nm : names)
    if (!base->has(nm)) return rcError("variable " + nm + " not found", 111);
  Datastore* ds = base;
  std::unique_ptr<Datastore> filtered;
  if ((ifExpr && !ifExpr->empty()) || (inRange && !inRange->empty())) {
    InRangeFilterResult fr;
    try {
      fr = applyIfAndInFilter(session, base->path(), ifExpr, inRange);
    } catch (const CobraError& ce) {
      return ojson(eval::engineError(cobraErrorStr(ce), ce.code));
    }
    if (!fr.ok) return inRangeRejectError(fr, inRange.value_or(std::string()), verb);
    filtered = std::make_unique<Datastore>(fr.dataPath);
    ds = filtered.get();
  }
  *nObs = static_cast<size_t>(ds->nRows());
  for (const auto& nm : names) {
    XVar v;
    v.name = nm;
    const std::string type = serset::storageType(session, *base, nm);
    const VarInfo vi = base->varinfo(nm);
    v.format = session.displayFormat(vi);
    auto vm = session.varMeta.find(nm);
    if (vm != session.varMeta.end() && vm->second.label.has_value()) v.label = *vm->second.label;
    auto lv = session.varLblname.find(nm);
    if (lv != session.varLblname.end()) v.valueLabel = lv->second;
    const cecon::Column& col = ds->col(nm);
    if (col.dtype == cecon::DType::Factor) {
      v.isString = true;
      v.width = type == "strL" ? std::numeric_limits<size_t>::max()
                               : static_cast<size_t>(std::max(1, std::atoi(type.c_str() + 3)));
      for (int64_t r = 0; r < ds->nRows(); ++r) {
        const int32_t code = col.codes()[r];
        v.str.push_back(code < 0 ? std::string() : col.levels[static_cast<size_t>(code)]);
      }
      if (type == "strL") {
        size_t w = 1;
        for (const auto& s : v.str) w = std::max(w, s.size());
        v.format = "strL";
        v.width = w;
      }
    } else {
      for (int64_t r = 0; r < ds->nRows(); ++r) v.num.push_back(col.f64()[r]);
    }
    out->push_back(std::move(v));
  }
  return std::nullopt;
}

// The SAS format ReadStat's export gives a Stata display format.
XField v8Field(const XVar& v) {
  XField f;
  if (v.isString) {
    f.form = "$";
    f.nfl = static_cast<int>(v.width);
    return f;
  }
  f.nfj = 1;
  std::string s = v.format;
  if (s.rfind("%-", 0) == 0) s = "%" + s.substr(2);
  if (s.rfind("%td", 0) == 0 || s.rfind("%d", 0) == 0) f.form = "DATE";
  else if (s.rfind("%tc", 0) == 0 || s.rfind("%tC", 0) == 0) f.form = "DATETIME";
  else if (!s.empty() && (s.back() == 'e')) f.form = "E";
  else if (!s.empty() && (s.back() == 'f' || s.back() == 'c')) f.form = "D";
  else f.form = "BEST";
  return f;
}

// SAS format names, which a version 5 value label cannot take because the
// label's name is written where a format's would be ([D] import sasxport5,
// Technical appendix A1.5, the "Known Reserved Word List"; any case). StataBE's
// export carries the same table in its library, every word of the manual's
// list and one more, `user`, which it lists first; that word is refused too.
const std::set<std::string>& sasFormatWords() {
  static const std::set<std::string> k = {
      "user", "best", "binary", "comma", "commax", "d", "date", "datetime", "dateampm", "day", "ddmmyy",
      "dollar", "dollarx", "downame", "e", "eurdfdd", "eurdfde", "eurdfdn", "eurdfdt", "eurdfdwn",
      "eurdfmn", "eurdfmy", "eurdfwdx", "eurdfwkx", "float", "fract", "hex", "hhmm", "hour", "ib",
      "ibr", "ieee", "julday", "julian", "percent", "minguo", "mmddyy", "mmss", "mmyy", "monname",
      "month", "monyy", "negparen", "nengo", "numx", "octal", "pd", "pdjulg", "pdjuli", "pib",
      "pibr", "pk", "pvalue", "qtr", "qtrr", "rb", "roman", "s370ff", "s370fib", "s370fibu",
      "s370fpd", "s370fpdu", "s370fpib", "s370frb", "s370fzd", "s370fzdl", "s370fzds", "s370fzdt",
      "s370fzdu", "ssn", "time", "timeampm", "tod", "weekdate", "weekdatx", "weekday", "worddate",
      "worddatx", "wordf", "words", "year", "yen", "yymm", "yymmdd", "yymon", "yyq", "yyqr", "z",
      "zd"};
  return k;
}

// The SAS formats a version 5 import reads as a %td variable (A3.5).
const std::set<std::string>& sasDateFormats() {
  static const std::set<std::string> k = {
      "DATE",     "EURDFDN",  "JULDAY",   "MONTH",  "QTRR",     "YEAR",     "DAY",
      "EURDFDWN", "JULIAN",   "MONYY",    "WEEKDATE", "YYMM",   "DDMMYY",   "EURDFMN",
      "MINGUO",   "NENGO",    "WEEKDATX", "YYMMDD", "DOWNAME",  "EURDFMY",  "MMDDYY",
      "PDJULG",   "WEEKDAY",  "YYMON",    "EURDFDD", "EURDFWDX", "MMYY",    "PDJULI",
      "WORDDATE", "YYQ",      "EURDFDE",  "EURDFWKX", "MONNAME", "QTR",     "WORDDATX", "YYQR"};
  return k;
}

// Version 5 names: at most 8 characters, compared without regard to case
// (A1.2, A2.2). Every name that already fits keeps itself upper-cased; a name
// that is too long, `forbidden`, or the same as one taken before it ignoring
// case is given the first 8 characters of its suggestion (`special` when it
// names one, else the name itself), upper-cased, with the last characters
// replaced by a counter 1, 2, ... until the result is free. Returns the index
// of every changed name, in order; `out` receives all of them.
//
// `formatNames` (value labels, which the file stores as format names): a SAS
// format name cannot end in a digit -- the width follows the name -- so a
// changed name never does: the counter is a letter sequence A, B, ..., Z, AA,
// ..., and a suggestion that would end in a digit takes the counter too.
// The scheme is PIET's: Stata documents only that a name is changed.
std::vector<size_t> planXptNames(const std::vector<std::string>& names,
                                 const std::set<std::string>& forbidden,
                                 const std::map<std::string, std::string>& special,
                                 std::vector<std::string>* out, bool formatNames = false) {
  out->assign(names.size(), std::string());
  std::set<std::string> taken;
  std::vector<size_t> changed;
  auto blocked = [&](const std::string& u) {
    return taken.count(u) != 0 || forbidden.count(lowerText(u)) != 0;
  };
  for (size_t i = 0; i < names.size(); ++i) {
    const std::string u = upper(names[i]);
    if (names[i].size() <= 8 && !special.count(lowerText(names[i])) && !blocked(u)) {
      (*out)[i] = u;
      taken.insert(u);
    } else {
      changed.push_back(i);
    }
  }
  for (size_t i : changed) {
    auto sp = special.find(lowerText(names[i]));
    const std::string base = upper(sp != special.end() ? sp->second : names[i].substr(0, 8));
    std::string pick = base;
    auto unusable = [&](const std::string& u) {
      return blocked(u) ||
             (formatNames && !u.empty() && std::isdigit(static_cast<unsigned char>(u.back())));
    };
    for (int k = 1; unusable(pick); ++k) {
      std::string suffix;
      if (formatNames) {
        for (int n = k; n > 0; n = (n - 1) / 26)
          suffix.insert(suffix.begin(), static_cast<char>('A' + (n - 1) % 26));
      } else {
        suffix = std::to_string(k);
      }
      pick = base.substr(0, 8 - suffix.size()) + suffix;
    }
    (*out)[i] = pick;
    taken.insert(pick);
  }
  return changed;
}

std::string renamingList(const std::vector<std::string>& from, const std::vector<std::string>& to,
                         const std::vector<size_t>& which) {
  // A blank line before and after the list (StataBE, bank 620c7aaff0cf9feb,
  // 471921aa5ab6144b).
  std::string msg = "\n";
  for (size_t i : which) {
    char line[200];
    std::snprintf(line, sizeof line, "\n%32s -> %s", from[i].c_str(), to[i].c_str());
    msg += line;
  }
  return msg + "\n";
}

// 2^249 (about 9.046e+74): version 5 refuses a number this large (A2.4a).
const double kXpt5Largest = std::ldexp(1.0, 249);

}  // namespace

ojson runExportSasxport(int version, const std::vector<std::string>& varlist,
                        const std::string& pathArg,
                        const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                        const std::optional<std::string>& ifExpr,
                        const std::optional<std::string>& inRange, SessionState& session) {
  const bool v8 = version == 8;
  const std::string verb = std::string("export sasxport") + (v8 ? "8" : "5");
  const char* suffix = v8 ? ".v8xpt" : ".xpt";
  const std::string path = withDefaultSuffix(resolveUserPath(session, pathArg), suffix);
  const std::string typed = typedFileName(pathArg, suffix);
  const bool replace = flag(opts, "replace");
  std::vector<XVar> vars;
  size_t nObs = 0;
  if (auto e = gather(session, varlist, ifExpr, inRange, verb, &vars, &nObs)) return *e;

  ojson out = ojson::array();
  // version 5: the value labels the exported variables use, in first-use
  // order, and the name each gets in the file.
  std::vector<std::string> labelSets, labelOut;
  if (!v8) {
    for (const XVar& v : vars)
      if (!v.isString && !v.valueLabel.empty() && session.labelDefs.count(v.valueLabel) &&
          std::find(labelSets.begin(), labelSets.end(), v.valueLabel) == labelSets.end())
        labelSets.push_back(v.valueLabel);
    // Names (A2.2): variables and value labels at most 8 characters, no two
    // the same ignoring case, no value label named after a SAS format.
    // Without `rename` any name that breaks a rule is r(110) with the
    // suggested names (StataBE, bank 847124c3309f9a56, 620c7aaff0cf9feb);
    // with it the suggestions are used in the file and listed. The names SAS
    // keeps for itself (_ALL_, _CMD_, _ERROR_, _IROC_, _MSG_, _N_) are
    // suggested with each underscore made a U (UALLU ... UNU): the whole table
    // StataBE's export carries, read from its library's strings.
    const bool rename = flag(opts, "rename");
    std::vector<std::string> varNames, varOut;
    for (const XVar& v : vars) varNames.push_back(v.name);
    const std::vector<size_t> varChanged =
        planXptNames(varNames, {},
                     {{"_all_", "uallu"}, {"_cmd_", "ucmdu"}, {"_error_", "uerroru"},
                      {"_iroc_", "uirocu"}, {"_msg_", "umsgu"}, {"_n_", "unu"}},
                     &varOut);
    const std::vector<size_t> labelChanged =
        planXptNames(labelSets, sasFormatWords(), {}, &labelOut, /*formatNames=*/true);
    if (!varChanged.empty() && !rename)
      return rcError("the following variable(s) have names that must be changed to fit into .xpt\n"
                     "format:  (suggested renamings shown):" +
                         renamingList(varNames, varOut, varChanged) +
                         "\nspecify option rename to save .xpt file with suggested names",
                     110);
    if (!labelChanged.empty() && !rename)
      return rcError("the following value label(s) have names that must be changed to fit into "
                     ".xpt\nformat:  (suggested renamings shown):" +
                         renamingList(labelSets, labelOut, labelChanged) +
                         "\nspecify option rename to save .xpt file with suggested names",
                     110);
    for (size_t i = 0; i < vars.size(); ++i) vars[i].outName = varOut[i];
    // The contents (A2.4): strings at most 200 bytes (bank 8957bf7fd0239699
    // r(459)), numbers below 2^249 in magnitude, no string with trailing
    // blanks -- the file pads strings with blanks, so they could not be read
    // back. The message texts are those in StataBE's library (the limit
    // printed %10.0e); the bank records neither refusal, so their r(459), the
    // code its string-length check answers, is PIET's choice by analogy, not
    // a measurement.
    for (const XVar& v : vars)
      if (v.isString && (v.width > 200 || v.format == "strL"))
        return rcError(v.name + ":  string variable too long for .xpt format", 459);
    for (const XVar& v : vars)
      for (double x : v.num)
        if (!std::isnan(x) && std::fabs(x) >= kXpt5Largest)
          return rcError(
              v.name + ":  variable contains |value| >=     9e+74; too large for .xpt format", 459);
    for (const XVar& v : vars)
      for (const std::string& s : v.str)
        if (!s.empty() && s.back() == ' ')
          return rcError(v.name + ":  string variable contains trailing blanks", 459);
    if (!varChanged.empty())
      out.push_back(shown("the following variable(s) were renamed in the output file:" +
                          renamingList(varNames, varOut, varChanged)));
    if (!labelChanged.empty())
      out.push_back(shown("the following value label(s) were renamed in the output file:" +
                          renamingList(labelSets, labelOut, labelChanged)));
  } else {
    for (XVar& v : vars) {
      v.outName = v.name;
      if (v.format == "strL")
        return rcError(v.name + ": strL variables cannot be written to a SAS transport file", 459);
    }
  }
  if (cecon::native_exists(path) && !replace) return rcError("file " + typed + " already exists", 602);

  std::vector<XField> fields;
  for (XVar& v : vars) {
    if (v8) {
      XField f = v8Field(v);
      if (f.form == "DATE")
        for (double& x : v.num)
          if (!std::isnan(x)) x *= 86400000.0;
      // A number of 16^63 or more has no IBM float. Stata's version 8 writer
      // documents no limit and the bank shows none, so PIET refuses it by
      // name instead of writing another number.
      for (double x : v.num)
        if (!ibmRepresentable(x))
          return ojson(eval::unsupportedOption(
              "value range", verb + ": " + v.name +
                                 " holds a number of 16^63 (7.2e+75) or more, which a SAS "
                                 "transport file cannot hold; what Stata writes for it is not "
                                 "established, so PIET writes nothing"));
      fields.push_back(f);
      continue;
    }
    // Version 5 formats (A2.5): the value label's name, else MMDDYY10. for a
    // %td variable and BEST12. for any other number. A string's format field
    // is left empty, as StataBE's files have it (bank 471921aa5ab6144b).
    XField f;
    if (!v.isString) {
      std::string fmt = v.format;
      if (fmt.rfind("%-", 0) == 0) fmt = "%" + fmt.substr(2);
      const auto at = std::find(labelSets.begin(), labelSets.end(), v.valueLabel);
      if (!v.valueLabel.empty() && at != labelSets.end()) {
        f.form = labelOut[static_cast<size_t>(at - labelSets.begin())];
      } else if (fmt.rfind("%td", 0) == 0) {
        f.form = "MMDDYY";
        f.nfl = 10;
      } else {
        f.form = "BEST";
        f.nfl = 12;
      }
    }
    fields.push_back(f);
  }
  for (XVar& v : vars)
    if (v.isString)
      for (std::string& s : v.str) s = s.substr(0, v.width);

  // A2.6 / A1.6: when every variable is a string, an observation is shorter
  // than 80 bytes and the last observation is blank, a reader cannot tell that
  // observation from the file's blank padding. A longer observation cannot
  // hide in the under-80 bytes of padding, so there is nothing to warn about.
  size_t obsBytes = 0;
  for (const XVar& v : vars) obsBytes += v.isString ? v.width : 8;
  if (!v8 && nObs > 0 && !vars.empty() && obsBytes < 80 &&
      std::all_of(vars.begin(), vars.end(),
                  [&](const XVar& v) { return v.isString && v.str[nObs - 1].empty(); }))
    out.push_back(shown(
        "warning: because of limitations of the .xpt format, this dataset may read back into "
        "Stata and other systems with fewer observations because all variables are string and "
        "the last observation contains all blanks.  One solution would be to add another "
        "variable to the dataset by typing \"gen x=0\" and then resaving the dataset."));
  const std::string member = v8 ? std::string("DATASET") : upper(stemOf(path).substr(0, 8));
  if (!writeBytes(path, transportFile(vars, nObs, member, session.dataLabel, v8, fields)))
    return rcError("file " + typed + " could not be opened", 603);
  out.push_back(shown("file " + typed + " saved"));

  if (!v8 && !labelSets.empty()) {
    // formats.xpf: FMTNAME $8, START $12, LABEL $40, one observation per
    // labelled value (bank 471921aa5ab6144b: ORIGIN 0 Domestic, ORIGIN 1 Foreign).
    std::vector<XVar> fv(3);
    fv[0].outName = "FMTNAME";
    fv[1].outName = "START";
    fv[2].outName = "LABEL";
    fv[0].width = 8;
    fv[1].width = 12;
    fv[2].width = 40;
    for (XVar& x : fv) x.isString = true;
    size_t rows = 0;
    for (size_t li = 0; li < labelSets.size(); ++li) {
      const std::string& set = labelSets[li];
      std::vector<std::pair<double, std::string>> entries;
      for (const auto& [code, text] : session.labelDefs.at(set)) {
        char* end = nullptr;
        const double value = std::strtod(code.c_str(), &end);
        if (end == code.c_str()) continue;  // an extended-missing label has no SAS start
        entries.emplace_back(value, text);
      }
      std::sort(entries.begin(), entries.end());
      for (const auto& [value, text] : entries) {
        fv[0].str.push_back(labelOut[li]);
        fv[1].str.push_back(eval::pythonFloatRepr(value).substr(0, 12));
        if (value == std::floor(value) && std::fabs(value) < 1e15)
          fv[1].str.back() = std::to_string(static_cast<long long>(value));
        fv[2].str.push_back(text.substr(0, 40));
        ++rows;
      }
    }
    std::vector<XField> ff(3);
    const std::string fpath = dirOf(path) + "formats.xpf";
    const std::string ftyped = dirOf(typed) + "formats.xpf";
    if (cecon::native_exists(fpath) && !replace)
      return rcError("file " + ftyped + " already exists", 602);
    if (!writeBytes(fpath, transportFile(fv, rows, "FORMATS", std::string(), false, ff)))
      return rcError("file " + ftyped + " could not be opened", 603);
    out.push_back(shown("file " + ftyped + " saved"));
  }

  if (v8 && flag(opts, "vallabfile")) {
    // A SAS program that defines the value labels (export_sasxport8.ado).
    std::string sasTyped = typed, sasPath = path;
    for (std::string* p : {&sasTyped, &sasPath}) {
      const size_t dot = p->find_last_of('.');
      const size_t slash = p->find_last_of('/');
      if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) p->resize(dot);
      *p += ".sas";
    }
    if (session.labelDefs.empty()) {
      out.push_back(shown("note: no value labels define in memory, therefore, no .sas file saved"));
      return out;
    }
    if (cecon::native_exists(sasPath) && !replace)
      return rcError("file " + sasTyped + " already exists", 602);
    std::string cwd = session.cwd.value_or(std::string());
    if (!cwd.empty() && cwd.back() != '/') cwd += '/';
    std::string text = "libname datapath '" + cwd + "' ;\n";
    text += "libname xptfile xport '" + cwd + typed.substr(typed.find_last_of('/') + 1) + "';\n";
    text += "\n\nproc copy in = xptfile out = datapath ;\n\nproc format library = work ;\n";
    for (const auto& [set, defs] : session.labelDefs) {
      text += "\tvalue " + upper(set) + "\n";
      std::vector<std::pair<long long, std::string>> entries;
      for (const auto& [code, lab] : defs) {
        char* end = nullptr;
        const double value = std::strtod(code.c_str(), &end);
        if (end == code.c_str() || value != std::floor(value)) continue;
        entries.emplace_back(static_cast<long long>(value), lab);
      }
      std::sort(entries.begin(), entries.end());
      for (size_t i = 0; i < entries.size(); ++i)
        text += "\t\t" + std::to_string(entries[i].first) + " = '" + entries[i].second + "'" +
                (i + 1 == entries.size() ? std::string(" ;\n") : std::string("\n"));
    }
    text += "\nquit ;";
    if (!writeBytes(sasPath, text)) return rcError("file " + sasTyped + " could not be opened", 603);
    out.push_back(shown("file " + sasTyped + " saved"));
  }
  return out;
}

namespace {

struct InVar {
  std::string name, label, form;
  bool isString = false;
  size_t len = 0, pos = 0;
};

// The first member of a transport file.
struct Transport {
  bool v8 = false;
  std::string dataLabel;
  std::vector<InVar> vars;
  std::string b;
  size_t at = 0, obsLen = 0, nObs = 0;
  std::string cell(size_t r, const InVar& v) const { return trimRight(b.substr(at + r * obsLen + v.pos, v.len)); }
  double number(size_t r, const InVar& v) const { return doubleOfIbm(b, at + r * obsLen + v.pos, v.len); }
  // SAS's ._ missing value: an underscore followed by zero bytes.
  bool isUnderscoreMissing(size_t r, const InVar& v) const {
    const size_t p = at + r * obsLen + v.pos;
    if (b[p] != '_') return false;
    for (size_t i = 1; i < std::min<size_t>(v.len, 8); ++i)
      if (b[p + i] != '\0') return false;
    return true;
  }
};

// A member starts at a MEMBER (version 5) or MEMBV8 header record, always on
// an 80-byte record boundary.
bool memberHeaderAt(const std::string& b, size_t at) {
  return at + 80 <= b.size() &&
         (b.compare(at, 48, "HEADER RECORD*******MEMBER  HEADER RECORD!!!!!!!") == 0 ||
          b.compare(at, 48, "HEADER RECORD*******MEMBV8  HEADER RECORD!!!!!!!") == 0);
}

// The offsets of the file's member headers, in file order.
std::vector<size_t> memberStarts(const std::string& b) {
  std::vector<size_t> starts;
  for (size_t at = 0; at + 80 <= b.size(); at += 80)
    if (memberHeaderAt(b, at)) starts.push_back(at);
  return starts;
}

// A member's dataset name: the first descriptor record after the member and
// descriptor headers holds it at bytes 8.. (8 characters, 32 in version 8).
std::string memberName(const std::string& b, size_t start, bool v8) {
  const size_t rec = start + 160;
  if (rec + 80 > b.size()) return std::string();
  return trimRight(b.substr(rec + 8, v8 ? 32 : 8));
}

// Reads one member of a transport file: the first, or the one named `member`
// (compared without case). nullopt with *notFound set when the file holds no
// member of that name; nullopt alone when it is not a transport file.
std::optional<Transport> readTransport(const std::string& path,
                                       const std::string& member = std::string(),
                                       bool* notFound = nullptr) {
  Transport t;
  std::ifstream in(cecon::to_native_path(path), std::ios::binary);
  t.b.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::string& b = t.b;
  const std::string libraryTag = "HEADER RECORD*******LIB";
  if (b.size() < 8 * 80 || b.compare(0, libraryTag.size(), libraryTag) != 0) return std::nullopt;
  t.v8 = b.compare(20, 5, "LIBV8") == 0;
  const std::vector<size_t> starts = memberStarts(b);
  if (starts.empty()) return std::nullopt;
  size_t pick = 0;
  if (!member.empty()) {
    pick = starts.size();
    for (size_t i = 0; i < starts.size(); ++i)
      if (lowerText(memberName(b, starts[i], t.v8)) == lowerText(member)) { pick = i; break; }
    if (pick == starts.size()) {
      if (notFound != nullptr) *notFound = true;
      return std::nullopt;
    }
  }
  // The member's data end where the next member begins, or at the file's end.
  const size_t memberEnd = pick + 1 < starts.size() ? starts[pick + 1] : b.size();
  size_t at = starts[pick];
  while (at + 80 <= memberEnd && b.compare(at + 20, 7, "NAMESTR") != 0 &&
         b.compare(at + 20, 7, "NAMSTV8") != 0)
    at += 80;
  if (at + 80 > memberEnd || at < 80) return std::nullopt;
  const int nvar = std::atoi(b.substr(at + 54, 4).c_str());
  // the member's data label (the descriptor's second record)
  t.dataLabel = trimRight(b.substr(at - 80 + 32, 40));
  // The namestr length is the member header's last field (140; 136 in files
  // from VAX/VMS).
  size_t nsLen = static_cast<size_t>(std::atoi(b.substr(starts[pick] + 74, 4).c_str()));
  if (nsLen != 136) nsLen = 140;
  at += 80;
  for (int i = 0; i < nvar; ++i) {
    const size_t n = at + nsLen * static_cast<size_t>(i);
    if (n + nsLen > memberEnd) return std::nullopt;
    InVar v;
    v.isString = rd16(b, n) == 2;
    v.len = static_cast<size_t>(rd16(b, n + 4));
    v.name = trimRight(b.substr(n + 8, 8));
    v.label = trimRight(b.substr(n + 16, 40));
    v.form = trimRight(b.substr(n + 56, 8));
    v.pos = static_cast<size_t>(rd32(b, n + 84));
    if (t.v8 && nsLen == 140) {
      const std::string longName = trimRight(b.substr(n + 88, 32));
      if (!longName.empty()) v.name = longName;
    }
    t.vars.push_back(v);
  }
  at += nsLen * static_cast<size_t>(nvar);
  at = (at + 79) / 80 * 80;
  while (at + 80 <= memberEnd && b.compare(at + 20, 3, "OBS") != 0) {
    // Version 8's label sections, between the namestrs and the data: LABELV8
    // entries carry a variable's number, name length and label length, then
    // the name and the label; LABELV9 ones add a format and an informat
    // length and text after the label. Each label replaces the 40-character
    // one of the namestr.
    const bool v8Labels = b.compare(at, 48, "HEADER RECORD*******LABELV8 HEADER RECORD!!!!!!!") == 0;
    const bool v9Labels = b.compare(at, 48, "HEADER RECORD*******LABELV9 HEADER RECORD!!!!!!!") == 0;
    if (!v8Labels && !v9Labels) {
      at += 80;
      continue;
    }
    const long count = std::strtol(b.substr(at + 48, 32).c_str(), nullptr, 10);
    size_t p = at + 80;
    for (long k = 0; k < count; ++k) {
      const size_t fixed = v9Labels ? 10 : 6;
      if (p + fixed > memberEnd) return std::nullopt;
      const int varno = rd16(b, p);
      const size_t nameLen = static_cast<size_t>(rd16(b, p + 2));
      const size_t labelLen = static_cast<size_t>(rd16(b, p + 4));
      size_t extra = 0;
      if (v9Labels) extra = static_cast<size_t>(rd16(b, p + 6)) + static_cast<size_t>(rd16(b, p + 8));
      if (p + fixed + nameLen + labelLen + extra > memberEnd) return std::nullopt;
      if (varno >= 1 && static_cast<size_t>(varno) <= t.vars.size())
        t.vars[static_cast<size_t>(varno) - 1].label = b.substr(p + fixed + nameLen, labelLen);
      p += fixed + nameLen + labelLen + extra;
    }
    at = (p + 79) / 80 * 80;
  }
  at += 80;
  t.at = at;
  // The observations end at the member's end; trailing blank padding to the
  // 80-byte record is not an observation. The padding is blanks and shorter
  // than 80 bytes, so only an all-blank observation that starts less than 80
  // bytes before the end can be padding; an observation of 80 bytes or more
  // never can, and its count is exact ([D] import sasxport5, Technical
  // appendix A1.6). A real blank observation is lost this way only when every
  // variable is a string and an observation is shorter than 80 bytes -- the
  // flaw the appendix describes and export's warning names.
  const size_t dataEnd = std::max(memberEnd, at);
  for (const auto& v : t.vars) t.obsLen = std::max(t.obsLen, v.pos + v.len);
  t.nObs = t.obsLen == 0 || at > memberEnd ? 0 : (dataEnd - at) / t.obsLen;
  while (t.nObs > 0 && dataEnd - (at + (t.nObs - 1) * t.obsLen) < 80) {
    const std::string row = b.substr(at + (t.nObs - 1) * t.obsLen, t.obsLen);
    if (row.find_first_not_of(' ') != std::string::npos) break;
    --t.nObs;
  }
  return t;
}

}  // namespace

ojson runImportSasxport(int version, const std::string& pathArg,
                        const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                        SessionState& session) {
  const bool v8 = version == 8;
  const char* suffix = v8 ? ".v8xpt" : ".xpt";
  const std::string path = withDefaultSuffix(resolveUserPath(session, pathArg), suffix);
  const std::string typed = typedFileName(pathArg, suffix);
  if (!cecon::native_exists(path)) return rcError("file " + typed + " not found", 601);
  // case(preserve|lower|upper), version 8 only: the import renames every
  // variable afterwards, as `rename _all, lower|upper` would.
  const std::string nameCase = lowerText(optText(opts, "case").value_or("preserve"));
  if (v8 && nameCase != "preserve" && nameCase != "lower" && nameCase != "upper")
    return rcError("option case() incorrectly specified", 198);
  if (!flag(opts, "clear") && session.hasData() && session.datasetChanged)
    return rcError("no; dataset in memory has changed since last saved", 4);
  // member(name), version 5: the member of that name; by default the first.
  // A name the file does not hold is r(601), PIET's choice by analogy with
  // import excel's missing worksheet: the bank records no such refusal.
  const std::string member = v8 ? std::string() : optText(opts, "member").value_or(std::string());
  bool memberMissing = false;
  std::optional<Transport> xp = readTransport(path, member, &memberMissing);
  if (memberMissing) return rcError("member " + member + " not found in " + typed, 601);
  if (!xp) return rcError("file " + typed + " not SAS XPORT format", 610);
  const std::vector<InVar>& vars = xp->vars;
  const size_t nObs = xp->nObs;
  const std::string dataLabel = xp->dataLabel;

  dtatable::Table t;
  t.dataLabel = v8 ? dataLabel : std::string();
  bool wantsLabels = false;  // version 5: a variable names a value label
  std::string labelWarning;
  for (const auto& v : vars) {
    dtatable::Column c;
    c.name = v8 ? v.name : lowerText(v.name);
    c.label = v.label;
    if (v.isString) {
      for (size_t r = 0; r < nObs; ++r) c.str.push_back(xp->cell(r, v));
      if (v8) {
        c.type = dtatable::compressedStringType(c.str);
      } else {
        c.type = "str" + std::to_string(std::max<size_t>(1, v.len));
      }
      const size_t w = c.type == "strL" ? 9 : std::stoul(c.type.substr(3));
      c.format = "%" + std::to_string(std::max<size_t>(9, w)) + "s";
    } else {
      for (size_t r = 0; r < nObs; ++r) c.num.push_back(xp->number(r, v));
      if (v8) {
        c.type = dtatable::integerType(c.num).value_or("double");
        if (v.form == "D") c.format = "%15.4g";
        else if (v.form == "E") c.format = "%15.4e";
        else if (v.form == "DATE") c.format = "%td";
        else if (v.form == "DATETIME") c.format = "%tc";
        else c.format = "%10.0g";
      } else {
        // Version 5 (A3.4a, A3.5): every number double; SAS's ._, which Stata
        // has no code for, is .u. The format field names a value label unless
        // it is a SAS format: a date one makes the variable %td, any other
        // %10.0g with no label.
        for (size_t r = 0; r < nObs; ++r)
          if (xp->isUnderscoreMissing(r, v)) c.num[r] = cecon::stata_missing('u' - 'a' + 1);
        c.type = "double";
        c.format = "%10.0g";
        if (sasDateFormats().count(upper(v.form))) {
          c.format = "%td";
        } else if (!v.form.empty() && !sasFormatWords().count(lowerText(v.form))) {
          c.valueLabel = lowerText(v.form);
          wantsLabels = true;
        }
      }
    }
    t.cols.push_back(std::move(c));
  }
  if (!v8) {
    // Version 5 reads the value labels export wrote to formats.xpf beside the
    // file (else FORMATS.xpf), unless novallabels; with neither there, a
    // variable that names a label is read without one, and a warning says so.
    std::map<std::string, std::map<int32_t, std::string>> sets;
    std::string fpath = dirOf(path) + "formats.xpf";
    if (!cecon::native_exists(fpath) && cecon::native_exists(dirOf(path) + "FORMATS.xpf"))
      fpath = dirOf(path) + "FORMATS.xpf";
    if (wantsLabels && !flag(opts, "novallabels") && !cecon::native_exists(fpath))
      labelWarning = "Warning:  file " + typed +
                     " contains variables with value labels, but value label file formats.xpf or "
                     "FORMATS.xpf could not be opened";
    if (!flag(opts, "novallabels") && cecon::native_exists(fpath)) {
      if (std::optional<Transport> fx = readTransport(fpath)) {
        const InVar *fmt = nullptr, *start = nullptr, *lab = nullptr;
        for (const InVar& v : fx->vars) {
          if (v.name == "FMTNAME") fmt = &v;
          if (v.name == "START") start = &v;
          if (v.name == "LABEL") lab = &v;
        }
        if (fmt && start && lab && fmt->isString && start->isString && lab->isString) {
          for (size_t r = 0; r < fx->nObs; ++r) {
            const std::string s = trim(fx->cell(r, *start));
            char* end = nullptr;
            const double value = std::strtod(s.c_str(), &end);
            if (s.empty() || *end != '\0' || value != std::floor(value)) continue;
            sets[lowerText(trim(fx->cell(r, *fmt)))][static_cast<int32_t>(value)] = fx->cell(r, *lab);
          }
        }
      }
    }
    for (auto& c : t.cols) {
      if (c.valueLabel.empty()) continue;
      if (!sets.count(c.valueLabel)) {
        c.valueLabel.clear();
        continue;
      }
      if (std::none_of(t.valueLabels.begin(), t.valueLabels.end(),
                       [&](const dtatable::ValueLabel& vl) { return vl.name == c.valueLabel; }))
        t.valueLabels.push_back({c.valueLabel, sets[c.valueLabel]});
    }
  }
  if (auto e = dtatable::loadIntoSession(t, session, "import_sasxport"); !e.is_null()) return e;
  // Version 5's import says nothing and leaves r() alone (bank 3835c544dd9d6630:
  // r(k_drop) from the `keep` before it survives).
  if (!v8) {
    ojson out = ojson::array();
    if (!labelWarning.empty()) out.push_back(shown(labelWarning));
    return out;
  }
  if (nameCase != "preserve") {
    // As import_sasxport8.ado does: the rename runs on the loaded data, and
    // when it fails (two names the same after the change: rename's "new name
    // specified repeatedly", r(198)) the data are cleared and its error is
    // the answer.
    ojson renamed = dispatch("quietly rename _all, " + nameCase, session);
    const ojson* bad = nullptr;
    if (renamed.is_object() && renamed.value("type", std::string()) == "error") bad = &renamed;
    if (renamed.is_array())
      for (const auto& b : renamed)
        if (b.is_object() && b.value("type", std::string()) == "error") { bad = &b; break; }
    if (bad != nullptr) {
      const ojson err = *bad;
      (void)dispatch("clear", session);
      return err;
    }
  }
  eval::replaceRClass(session.eval);
  session.eval.rValues.set("N", static_cast<double>(nObs));
  session.eval.rValues.set("k", static_cast<double>(vars.size()));
  eval::declareRPosted(session.eval, "import sasxport8", {"N", "k"});
  return shown("(" + std::to_string(vars.size()) + " var" + (vars.size() == 1 ? "" : "s") + ", " +
               std::to_string(nObs) + " obs)");
}

ojson runImportDbase(const std::string& pathArg,
                     const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                     SessionState& session) {
  const std::string path = withDefaultSuffix(resolveUserPath(session, pathArg), ".dbf");
  const std::string typed = typedFileName(pathArg, ".dbf");
  if (!cecon::native_exists(path)) return rcError("file " + typed + " not found", 601);
  if (!flag(opts, "clear") && session.hasData() && session.datasetChanged)
    return rcError("no; dataset in memory has changed since last saved", 4);
  std::string nameCase = optText(opts, "case").value_or("preserve");
  if (nameCase != "preserve" && nameCase != "lower" && nameCase != "upper")
    return rcError("option case() incorrectly specified", 198);
  std::string why;
  std::optional<dbase::DbfFile> dbf = dbase::readDbf(path, &why);
  if (!dbf) return rcError("file " + typed + " " + why, 610);
  dbase::applyNameCase(&dbf->table, nameCase);
  const size_t n = dbf->table.rows(), k = dbf->table.cols.size();
  dbf->table.chars = {{"_dta", "dbf_year", std::to_string(dbf->year)},
                      {"_dta", "dbf_month", std::to_string(dbf->month)},
                      {"_dta", "dbf_day", std::to_string(dbf->day)},
                      {"_dta", "dbf_version", std::to_string(dbf->version)}};
  if (auto e = dtatable::loadIntoSession(dbf->table, session, "import_dbase"); !e.is_null()) return e;
  eval::replaceRClass(session.eval);
  session.eval.rValues.set("N", static_cast<double>(n));
  session.eval.rValues.set("k", static_cast<double>(k));
  eval::declareRPosted(session.eval, "import dbase", {"N", "k"});
  return shown("(" + std::to_string(k) + " var" + (k == 1 ? "" : "s") + ", " + std::to_string(n) +
               " obs)");
}

ojson runExportDbase(const std::vector<std::string>& varlist, const std::string& pathArg,
                     const std::vector<std::pair<std::string, eval::OptValue>>& opts,
                     const std::optional<std::string>& ifExpr,
                     const std::optional<std::string>& inRange, SessionState& session) {
  (void)pathArg;
  (void)opts;
  std::vector<XVar> vars;
  size_t nObs = 0;
  if (auto e = gather(session, varlist, ifExpr, inRange, "export dbase", &vars, &nObs)) return *e;
  // dBase IV's limits, in export_dbase.ado's order: the variable count, each
  // name (at most 10 characters, bank bde98e9f111c05b3), strL and str# > 254,
  // then the observation count and width; a %tc variable has no dBase field
  // type (bank e8b1d06979ed9777: r(120)).
  if (vars.size() > 255)
    return rcError("too many variables specified\n    Number of variables must be less than 255.", 103);
  size_t width = 0;
  for (const XVar& v : vars) {
    if (v.name.size() > 10) return rcError(v.name + ": variable name must be less than 10 characters", 693);
    if (v.isString && v.format == "strL") return rcError("variable " + v.name + " cannot be a strL", 693);
    if (v.isString && v.width > 254)
      return rcError("variable " + v.name + " cannot exceed 254 characters in length", 108);
    width += v.isString ? v.width : 8;
  }
  if (nObs > 1000000000)
    return rcError("too many observations specified\n    Number of observations must be less than "
                   "1,000,000,000.",
                   901);
  if (width > 4000)
    return rcError("invalid observation width\n    Observation width must be less than 4000.", 902);
  for (const XVar& v : vars) {
    std::string f = v.format;
    if (f.rfind("%-", 0) == 0) f = "%" + f.substr(2);
    if (f.rfind("%tc", 0) == 0 || f.rfind("%tC", 0) == 0)
      return rcError("invalid %format\n    %tc is not a valid dBase date format.", 120);
  }
  return ojson(eval::refusedCommand("export dbase", "dbase_writer_not_implemented"));
}

}  // namespace piet::handlers
