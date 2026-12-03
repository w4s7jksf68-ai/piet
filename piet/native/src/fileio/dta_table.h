// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// A small dataset built column by column inside PIET (no engine frame) and
// written as a format-118 .dta. The foreign-format readers (shapefile, dBase,
// SAS XPORT) build one of these: the file they write is either a dataset the
// command itself saves (spshape2dta) or a scratch file `use` then loads, so
// every storage type, display format, label and characteristic arrives the way
// a Stata file carries it. Private to fileio/.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "vendor/nlohmann/json.hpp"

namespace piet {
class SessionState;
}

namespace piet::dtatable {

struct Column {
  std::string name;
  // byte | int | long | float | double | str# | strL
  std::string type;
  std::string format;
  std::string label;
  std::vector<double> num;       // numeric columns; NaN = missing (its kind kept)
  std::vector<std::string> str;  // string columns (strL: any bytes)
  bool binary = false;           // strL cells are binary (GSO type 129), not text
  std::string valueLabel;        // name of a table in Table::valueLabels, or ""
  bool isString() const { return type.rfind("str", 0) == 0; }
};

struct ValueLabel {
  std::string name;
  std::map<int32_t, std::string> map;
};

struct Char {
  std::string var;  // "_dta" or a variable name
  std::string name;
  std::string value;
};

struct Table {
  std::vector<Column> cols;
  std::vector<Char> chars;
  std::vector<std::string> sortedBy;  // names, in order
  std::string dataLabel;
  std::string timestamp;  // "dd Mon yyyy hh:mm" or empty
  std::vector<ValueLabel> valueLabels;
  size_t rows() const;
};

// The smallest integer type holding every value of `v` (missing allowed), or
// nullopt when a value is not an integer or lies outside long's range.
std::optional<std::string> integerType(const std::vector<double>& v);

// The type `compress` leaves a double column: byte/int/long when integer,
// else double (compress never demotes a double to float).
std::string compressedNumericType(const std::vector<double>& v);

// str# of the longest value (at least str1), strL past 2045 bytes.
std::string compressedStringType(const std::vector<std::string>& v);

// The time stamp Stata writes into a saved file, from the local clock.
std::string nowStamp();

// Writes `t` to `path`; returns an error message on failure.
std::optional<std::string> write118(const Table& t, const std::string& path);

// Makes `t` the data in memory (through a scratch .dta and `use`): the data
// carry no file name and count as changed, as after an import. Returns the
// error block of a failure, or null.
nlohmann::ordered_json loadIntoSession(const Table& t, SessionState& session, const char* prefix);

}  // namespace piet::dtatable
