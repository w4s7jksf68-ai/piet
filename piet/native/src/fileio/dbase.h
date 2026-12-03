// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// dBase III/IV (.dbf) reading, shared by `import dbase` and `spshape2dta`.
// Private to fileio/.
#pragma once

#include <optional>
#include <string>

#include "dta_table.h"

namespace piet::dbase {

struct DbfFile {
  int version = 0;  // the header's first byte
  int year = 0, month = 0, day = 0;  // last-update date as stored (year since 1900)
  dtatable::Table table;  // one column per field, typed as `import dbase` leaves them
};

// Reads `path`. nullopt + `*why` set when the file is not a version III/IV
// dBase file or is cut short.
std::optional<DbfFile> readDbf(const std::string& path, std::string* why);

// `case(preserve|lower|upper)`: renames the table's columns.
void applyNameCase(dtatable::Table* t, const std::string& nameCase);

}  // namespace piet::dbase
