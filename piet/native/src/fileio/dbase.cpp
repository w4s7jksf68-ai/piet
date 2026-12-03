// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// dBase (.dbf) reading. The layout is the dBase III/IV table file: a 32-byte
// header (version, last-update date, record count, header and record sizes),
// one 32-byte descriptor per field ended by 0x0D, then fixed-width records led
// by a deletion flag. What `import dbase` makes of it (StataBE 19.5, read back
// from the fx.dta spshape2dta saved for vs-stata bank cell ed89085a8922cee1):
// a character field is a string variable, a numeric field (N, F) a numeric one
// shown with %<width>.<decimals>f, a date field (D) a %td one, every variable
// labelled with its field name, and the types left as `compress` leaves them
// (numbers start as doubles, dates as longs: import_dbase's Mata).
#include "dbase.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>

#include "io/win_compat.h"

namespace piet::dbase {

namespace {

unsigned u8(const std::string& b, size_t at) { return static_cast<unsigned char>(b[at]); }
uint32_t u32le(const std::string& b, size_t at) {
  return u8(b, at) | (u8(b, at + 1) << 8) | (u8(b, at + 2) << 16) |
         (static_cast<uint32_t>(u8(b, at + 3)) << 24);
}
unsigned u16le(const std::string& b, size_t at) { return u8(b, at) | (u8(b, at + 1) << 8); }

std::string trimRight(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
  return s;
}

std::string trimBoth(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\0')) ++a;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\0')) --b;
  return s.substr(a, b - a);
}

double numberOf(const std::string& field) {
  const std::string t = trimBoth(field);
  if (t.empty()) return std::numeric_limits<double>::quiet_NaN();
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (end == nullptr || *end != '\0' || !std::isfinite(v))
    return std::numeric_limits<double>::quiet_NaN();
  return v;
}

// A dBase date (8 digits, yyyymmdd) as days since 01jan1960; NaN when blank
// or not a calendar date.
double dateOf(const std::string& field) {
  const std::string t = trimBoth(field);
  if (t.size() != 8 || t.find_first_not_of("0123456789") != std::string::npos)
    return std::numeric_limits<double>::quiet_NaN();
  const int y = std::atoi(t.substr(0, 4).c_str());
  const int m = std::atoi(t.substr(4, 2).c_str());
  const int d = std::atoi(t.substr(6, 2).c_str());
  static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  if (m < 1 || m > 12 || d < 1 || d > kDays[m - 1] + (m == 2 && leap ? 1 : 0))
    return std::numeric_limits<double>::quiet_NaN();
  // Days from the civil date (proleptic Gregorian), counted from 01jan1960.
  const int yy = m <= 2 ? y - 1 : y;
  const int era = (yy >= 0 ? yy : yy - 399) / 400;
  const int yoe = yy - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const long days1970 = static_cast<long>(era) * 146097 + doe - 719468;
  return static_cast<double>(days1970 + 3653);
}

}  // namespace

std::optional<DbfFile> readDbf(const std::string& path, std::string* why) {
  std::ifstream in(cecon::to_native_path(path), std::ios::binary);
  if (!in) {
    *why = "could not be opened";
    return std::nullopt;
  }
  const std::string b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (b.size() < 33) {
    *why = "is not a dBase file";
    return std::nullopt;
  }
  DbfFile out;
  out.version = static_cast<int>(u8(b, 0));
  if ((out.version & 0x07) != 3 && (out.version & 0x07) != 4) {
    *why = "is not a version III or IV dBase file";
    return std::nullopt;
  }
  out.year = static_cast<int>(u8(b, 1));
  out.month = static_cast<int>(u8(b, 2));
  out.day = static_cast<int>(u8(b, 3));
  const uint32_t nrec = u32le(b, 4);
  const size_t headerLen = u16le(b, 8);
  const size_t recLen = u16le(b, 10);

  struct Field { std::string name; char type; size_t width; int decimals; size_t offset; };
  std::vector<Field> fields;
  size_t at = 32, offset = 1;  // byte 0 of a record is the deletion flag
  while (at + 32 <= b.size() && b[at] != '\x0d') {
    Field f;
    f.name = b.substr(at, 11);
    f.name = f.name.substr(0, f.name.find('\0'));
    f.name = trimRight(f.name);
    f.type = static_cast<char>(std::toupper(static_cast<unsigned char>(b[at + 11])));
    f.width = u8(b, at + 16);
    f.decimals = static_cast<int>(u8(b, at + 17));
    f.offset = offset;
    offset += f.width;
    fields.push_back(f);
    at += 32;
  }
  if (at >= b.size() || headerLen > b.size()) {
    *why = "is not a dBase file";
    return std::nullopt;
  }

  std::vector<std::vector<std::string>> cells(fields.size());
  for (uint32_t r = 0; r < nrec; ++r) {
    const size_t start = headerLen + static_cast<size_t>(r) * recLen;
    if (start + recLen > b.size()) break;  // a file cut short keeps the whole records it has
    if (b[start] == '*') continue;         // a record flagged deleted
    for (size_t i = 0; i < fields.size(); ++i)
      cells[i].push_back(b.substr(start + fields[i].offset, fields[i].width));
  }

  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& f = fields[i];
    dtatable::Column c;
    c.name = f.name;
    c.label = f.name;
    if (f.type == 'N' || f.type == 'F') {
      // A number is read as a double and then compressed (import_dbase.ado
      // ends with `compress`, which demotes a double only to an integer type).
      for (const auto& s : cells[i]) c.num.push_back(numberOf(s));
      c.type = dtatable::compressedNumericType(c.num);
      c.format = "%" + std::to_string(f.width) + "." + std::to_string(f.decimals) + "f";
    } else if (f.type == 'D') {
      // A date field (yyyymmdd) is a %td variable, held as a long before the
      // compress; a blank or impossible date is missing.
      for (const auto& s : cells[i]) c.num.push_back(dateOf(s));
      c.type = dtatable::compressedNumericType(c.num);
      c.format = "%td";
    } else {
      for (const auto& s : cells[i]) c.str.push_back(trimRight(s));
      c.type = dtatable::compressedStringType(c.str);
      const size_t w = c.type == "strL" ? 9 : std::stoul(c.type.substr(3));
      c.format = "%" + std::to_string(std::max<size_t>(9, w)) + "s";
    }
    out.table.cols.push_back(std::move(c));
  }
  return out;
}

void applyNameCase(dtatable::Table* t, const std::string& nameCase) {
  if (nameCase.empty() || nameCase == "preserve") return;
  for (auto& c : t->cols)
    for (char& ch : c.name)
      ch = static_cast<char>(nameCase == "lower" ? std::tolower(static_cast<unsigned char>(ch))
                                                 : std::toupper(static_cast<unsigned char>(ch)));
}

}  // namespace piet::dbase
