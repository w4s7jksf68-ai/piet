// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Format-118 writer for dtatable::Table ([P] dta: the XML-tagged container,
// LSF byte order, fixed-width name/format/label fields, strLs as GSO records).
#include "dta_table.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>

#include "data/missing.h"  // cecon::missing_kind -- .a .. .z keep their kind
#include "io/win_compat.h"
#include "piet/dispatcher.h"
#include "piet/scratch_seq.h"
#include "piet/session_state.h"

namespace piet::dtatable {

size_t Table::rows() const {
  if (cols.empty()) return 0;
  const Column& c = cols.front();
  return c.isString() ? c.str.size() : c.num.size();
}

std::optional<std::string> integerType(const std::vector<double>& v) {
  double lo = 0.0, hi = 0.0;
  bool any = false;
  for (double x : v) {
    if (std::isnan(x)) continue;
    if (x != std::floor(x)) return std::nullopt;
    if (!any) { lo = hi = x; any = true; }
    lo = std::min(lo, x);
    hi = std::max(hi, x);
  }
  if (!any || (lo >= -127 && hi <= 100)) return std::string("byte");
  if (lo >= -32767 && hi <= 32740) return std::string("int");
  if (lo >= -2147483647.0 && hi <= 2147483620.0) return std::string("long");
  return std::nullopt;
}

std::string compressedNumericType(const std::vector<double>& v) {
  // compress demotes a double only to an integer type ([D] compress: doubles
  // to longs, ints, or bytes), never to float.
  if (auto t = integerType(v)) return *t;
  return "double";
}

std::string compressedStringType(const std::vector<std::string>& v) {
  size_t w = 1;
  for (const auto& s : v) w = std::max(w, s.size());
  return w > 2045 ? std::string("strL") : "str" + std::to_string(w);
}

std::string nowStamp() {
  static const char* kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  const std::time_t now = std::time(nullptr);
  std::tm tmv{};
#if defined(_WIN32)
  localtime_s(&tmv, &now);
#else
  localtime_r(&now, &tmv);
#endif
  char buf[32];
  std::snprintf(buf, sizeof buf, "%2d %s %04d %02d:%02d", tmv.tm_mday, kMon[tmv.tm_mon],
                tmv.tm_year + 1900, tmv.tm_hour, tmv.tm_min);
  return buf;
}

namespace {

template <class T>
void putLE(std::string& o, T v, size_t bytes = sizeof(T)) {
  for (size_t i = 0; i < bytes; ++i) o.push_back(static_cast<char>((static_cast<uint64_t>(v) >> (8 * i)) & 0xff));
}
void putFixed(std::string& o, const std::string& s, size_t width) {
  std::string f = s.substr(0, width - 1);
  f.resize(width, '\0');
  o += f;
}

uint16_t typeCode(const Column& c) {
  if (c.type == "byte") return 65530;
  if (c.type == "int") return 65529;
  if (c.type == "long") return 65528;
  if (c.type == "float") return 65527;
  if (c.type == "double") return 65526;
  if (c.type == "strL") return 32768;
  return static_cast<uint16_t>(std::stoi(c.type.substr(3)));
}

void putNumber(std::string& o, const std::string& type, double v) {
  const bool miss = std::isnan(v);
  const int kind = miss ? cecon::missing_kind(v) : 0;  // 0 = `.`, 1..26 = .a .. .z
  if (type == "byte") {
    putLE<uint8_t>(o, static_cast<uint8_t>(miss ? 101 + kind : static_cast<int8_t>(v)));
  } else if (type == "int") {
    putLE<uint16_t>(o, static_cast<uint16_t>(miss ? 32741 + kind : static_cast<int16_t>(v)));
  } else if (type == "long") {
    putLE<uint32_t>(o, static_cast<uint32_t>(miss ? 2147483621 + kind : static_cast<int32_t>(v)));
  } else if (type == "float") {
    uint32_t bits = 0x7f000000u + (static_cast<uint32_t>(kind) << 11);
    if (!miss) {
      const float f = static_cast<float>(v);
      std::memcpy(&bits, &f, 4);
    }
    putLE<uint32_t>(o, bits);
  } else {
    uint64_t bits = 0x7fe0000000000000ull + (static_cast<uint64_t>(kind) << 40);
    if (!miss) std::memcpy(&bits, &v, 8);
    putLE<uint64_t>(o, bits);
  }
}

}  // namespace

std::optional<std::string> write118(const Table& t, const std::string& path) {
  const size_t K = t.cols.size();
  const size_t N = t.rows();
  std::string o;
  uint64_t map[14] = {};
  o += "<stata_dta><header><release>118</release><byteorder>LSF</byteorder><K>";
  putLE<uint16_t>(o, static_cast<uint16_t>(K));
  o += "</K><N>";
  putLE<uint64_t>(o, N);
  o += "</N><label>";
  putLE<uint16_t>(o, static_cast<uint16_t>(t.dataLabel.size()));
  o += t.dataLabel;
  o += "</label><timestamp>";
  putLE<uint8_t>(o, static_cast<uint8_t>(t.timestamp.size()));
  o += t.timestamp;
  o += "</timestamp></header>";
  map[1] = o.size();
  o += "<map>";
  const size_t mapAt = o.size();
  o.append(14 * 8, '\0');
  o += "</map>";
  map[2] = o.size();
  o += "<variable_types>";
  for (const Column& c : t.cols) putLE<uint16_t>(o, typeCode(c));
  o += "</variable_types>";
  map[3] = o.size();
  o += "<varnames>";
  for (const Column& c : t.cols) putFixed(o, c.name, 129);
  o += "</varnames>";
  map[4] = o.size();
  o += "<sortlist>";
  for (const std::string& s : t.sortedBy) {
    for (size_t i = 0; i < K; ++i)
      if (t.cols[i].name == s) putLE<uint16_t>(o, static_cast<uint16_t>(i + 1));
  }
  for (size_t i = t.sortedBy.size(); i <= K; ++i) putLE<uint16_t>(o, 0);
  o += "</sortlist>";
  map[5] = o.size();
  o += "<formats>";
  for (const Column& c : t.cols) putFixed(o, c.format, 57);
  o += "</formats>";
  map[6] = o.size();
  o += "<value_label_names>";
  for (const Column& c : t.cols) putFixed(o, c.valueLabel, 129);
  o += "</value_label_names>";
  map[7] = o.size();
  o += "<variable_labels>";
  for (const Column& c : t.cols) putFixed(o, c.label, 321);
  o += "</variable_labels>";
  map[8] = o.size();
  o += "<characteristics>";
  for (const Char& ch : t.chars) {
    o += "<ch>";
    putLE<uint32_t>(o, static_cast<uint32_t>(258 + ch.value.size() + 1));
    putFixed(o, ch.var, 129);
    putFixed(o, ch.name, 129);
    o += ch.value;
    o.push_back('\0');
    o += "</ch>";
  }
  o += "</characteristics>";
  map[9] = o.size();
  o += "<data>";
  struct Gso { uint32_t v; uint64_t obs; const std::string* s; bool binary; };
  std::vector<Gso> gsos;
  for (size_t r = 0; r < N; ++r) {
    for (size_t i = 0; i < K; ++i) {
      const Column& c = t.cols[i];
      if (c.type == "strL") {
        const std::string& s = c.str[r];
        if (s.empty()) {
          putLE<uint64_t>(o, 0);
        } else {
          putLE<uint16_t>(o, static_cast<uint16_t>(i + 1));
          putLE<uint64_t>(o, r + 1, 6);
          gsos.push_back({static_cast<uint32_t>(i + 1), r + 1, &s, c.binary});
        }
      } else if (c.isString()) {
        std::string cell = c.str[r].substr(0, typeCode(c));
        cell.resize(typeCode(c), '\0');
        o += cell;
      } else {
        putNumber(o, c.type, c.num[r]);
      }
    }
  }
  o += "</data>";
  map[10] = o.size();
  o += "<strls>";
  for (const Gso& g : gsos) {
    o += "GSO";
    putLE<uint32_t>(o, g.v);
    putLE<uint64_t>(o, g.obs);
    putLE<uint8_t>(o, static_cast<uint8_t>(g.binary ? 129 : 130));
    putLE<uint32_t>(o, static_cast<uint32_t>(g.s->size() + (g.binary ? 0 : 1)));
    o += *g.s;
    if (!g.binary) o.push_back('\0');
  }
  o += "</strls>";
  map[11] = o.size();
  o += "<value_labels>";
  for (const ValueLabel& vl : t.valueLabels) {
    // n, txtlen, off[n], val[n], txt (each text NUL-ended); the length
    // prefix counts that table only.
    std::string txt, offs, vals;
    for (const auto& [value, text] : vl.map) {
      putLE<uint32_t>(offs, static_cast<uint32_t>(txt.size()));
      putLE<uint32_t>(vals, static_cast<uint32_t>(value));
      txt += text;
      txt.push_back('\0');
    }
    o += "<lbl>";
    putLE<uint32_t>(o, static_cast<uint32_t>(8 + offs.size() + vals.size() + txt.size()));
    putFixed(o, vl.name, 129);
    o.append(3, '\0');
    putLE<uint32_t>(o, static_cast<uint32_t>(vl.map.size()));
    putLE<uint32_t>(o, static_cast<uint32_t>(txt.size()));
    o += offs;
    o += vals;
    o += txt;
    o += "</lbl>";
  }
  o += "</value_labels>";
  map[12] = o.size();
  o += "</stata_dta>";
  map[13] = o.size();
  for (int i = 0; i < 14; ++i) {
    std::string b;
    putLE<uint64_t>(b, map[i]);
    std::memcpy(&o[mapAt + 8 * static_cast<size_t>(i)], b.data(), 8);
  }
  std::ofstream f(cecon::to_native_path(path), std::ios::binary | std::ios::trunc);
  if (!f) return std::string("could not be opened");
  f.write(o.data(), static_cast<std::streamsize>(o.size()));
  if (!f) return std::string("could not be written");
  return std::nullopt;
}

nlohmann::ordered_json loadIntoSession(const Table& t, SessionState& session, const char* prefix) {
  const std::string scratch = piet::mintScratchPath(session.workdir(), prefix) + ".dta";
  if (auto e = write118(t, scratch)) {
    nlohmann::ordered_json err;
    err["type"] = "error";
    err["code"] = "engine_error";
    err["message"] = "the imported data could not be staged: " + *e;
    err["reason"] = "r(693)";
    return err;
  }
  nlohmann::ordered_json used = dispatch("quietly use \"" + scratch + "\", clear", session);
  cecon::native_unlink(scratch);
  // The `use` memoised its conversion under a path no later `use` can name.
  session.dropUseCaches();
  auto isError = [](const nlohmann::ordered_json& b) {
    return b.is_object() && b.value("type", std::string()) == "error";
  };
  if (isError(used)) return used;
  if (used.is_array())
    for (const auto& b : used)
      if (isError(b)) return b;
  session.setCurrentFile("", false);
  session.datasetChanged = true;
  return nullptr;
}

}  // namespace piet::dtatable
