// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// `spshape2dta` ([SP] spshape2dta) and the forms of `spset` ([SP] spset) a
// translated shapefile is read back with: the query and `spset, clear`.
//
// spshape2dta reads NAME.shp (ESRI shapefile: point, polyline or polygon) and
// NAME.dbf (its attribute table) and writes two datasets to the current
// directory without touching the data in memory:
//   NAME_shp.dta  _ID, _X, _Y, rec_header, shape_order -- one row per vertex,
//                 each part led by a row of missing coordinates; rec_header
//                 holds the record's header bytes on the record's first row.
//   NAME.dta      _ID, _CX, _CY and the attributes, spset to NAME_shp.dta.
// What the files hold was read back from the pair StataBE 19.5 wrote for vs-stata
// bank cell ed89085a8922cee1 (a two-record polygon file, one with a hole).
// _CX/_CY are spset's area centroid: about the mean of the distinct vertices
// (each part's closing vertex left out), the polygon moment over consecutive
// vertex pairs, summed across all parts of the unit, so a hole -- wound the
// other way -- subtracts. For the bank's square with a square hole that is
// 2.0333..., for its L shape 5.1.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "file_command_support.h"
#include "dbase.h"
#include "dta_table.h"
#include "io/win_compat.h"
#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/exprfns.h"
#include "piet/eval/session.h"
#include "piet/handlers/io.h"
#include "piet/session_state.h"
#include "piet/user_paths.h"

namespace {

const piet::eval::OptVocab& kVocabSpshape2dta =
    piet::eval::registerOptVocab({"spshape2dta"}, {{"saving", "replace"}, {}, {}});

// spset's own forms: the query (no words) and `, clear` run here; defining or
// modifying a setting is refused by name.
const piet::eval::OptVocab& kVocabSpset = piet::eval::registerOptVocab(
    {"spset"},
    {{"clear"},
     {"modify", "coordsys", "coord", "nocoord", "shpfile", "noshpfile", "drop", "replace"},
     {}});

}  // namespace

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace file_command_detail;

namespace {

constexpr double kMissing = std::numeric_limits<double>::quiet_NaN();

ojson errorRc(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

ojson textLine(const std::string& text) {
  ojson b;
  b["type"] = "display";
  b["text"] = text;
  return b;
}

uint32_t be32(const std::string& b, size_t at) {
  return (static_cast<uint32_t>(static_cast<unsigned char>(b[at])) << 24) |
         (static_cast<uint32_t>(static_cast<unsigned char>(b[at + 1])) << 16) |
         (static_cast<uint32_t>(static_cast<unsigned char>(b[at + 2])) << 8) |
         static_cast<uint32_t>(static_cast<unsigned char>(b[at + 3]));
}
int32_t le32(const std::string& b, size_t at) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; --i) v = (v << 8) | static_cast<unsigned char>(b[at + static_cast<size_t>(i)]);
  return static_cast<int32_t>(v);
}
double le64d(const std::string& b, size_t at) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | static_cast<unsigned char>(b[at + static_cast<size_t>(i)]);
  double d = 0.0;
  std::memcpy(&d, &v, 8);
  return d;
}

struct ShpRecord {
  std::string header;  // content length (big-endian, 16-bit words) + content up to the points
  std::vector<std::vector<std::pair<double, double>>> parts;
  bool null = false;
};

struct ShpFile {
  int code = 0, version = 0, type = 0;
  double box[8] = {};  // xmin ymin xmax ymax zmin zmax mmin mmax
  std::vector<ShpRecord> records;
};

// nullopt + *why when the file is not a polygon or polyline shapefile this
// reader knows.
std::optional<ShpFile> readShp(const std::string& path, std::string* why) {
  std::ifstream in(cecon::to_native_path(path), std::ios::binary);
  const std::string b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (b.size() < 100 || be32(b, 0) != 9994) {
    *why = "not a shapefile";
    return std::nullopt;
  }
  ShpFile f;
  f.code = static_cast<int>(be32(b, 0));
  f.version = le32(b, 28);
  f.type = le32(b, 32);
  for (int i = 0; i < 8; ++i) f.box[i] = le64d(b, 36 + 8 * static_cast<size_t>(i));
  if (f.type != 1 && f.type != 3 && f.type != 5) {
    *why = "shape type " + std::to_string(f.type) +
           " is not read by this build (point, polyline and polygon files are)";
    return std::nullopt;
  }
  size_t at = 100;
  while (at + 8 <= b.size()) {
    const size_t len = static_cast<size_t>(be32(b, at + 4)) * 2;
    const size_t c = at + 8;
    if (c + len > b.size() || len < 4) {
      *why = "record cut short";
      return std::nullopt;
    }
    ShpRecord r;
    const int type = le32(b, c);
    if (type == 0) {
      r.null = true;
      r.header = b.substr(at + 4, 4) + b.substr(c, 4);
    } else if (f.type == 1) {
      // A point: its record header is the content length and the shape type
      // (StataBE's pt_shp.dta, tests/eval/golden/aer_geo_oracle.log).
      if (type != 1 || len < 20) {
        *why = "record of an unexpected shape type";
        return std::nullopt;
      }
      r.header = b.substr(at + 4, 4) + b.substr(c, 4);
      r.parts.push_back({{le64d(b, c + 4), le64d(b, c + 12)}});
    } else {
      if (type != f.type || len < 44) {
        *why = "record of an unexpected shape type";
        return std::nullopt;
      }
      const int32_t nParts = le32(b, c + 36), nPoints = le32(b, c + 40);
      const size_t pts = c + 44 + 4 * static_cast<size_t>(std::max(nParts, 0));
      if (nParts < 0 || nPoints < 0 || pts + 16 * static_cast<size_t>(nPoints) > c + len) {
        *why = "record cut short";
        return std::nullopt;
      }
      r.header = b.substr(at + 4, 4) + b.substr(c, pts - c);
      for (int32_t p = 0; p < nParts; ++p) {
        const int32_t from = le32(b, c + 44 + 4 * static_cast<size_t>(p));
        const int32_t to = p + 1 < nParts ? le32(b, c + 48 + 4 * static_cast<size_t>(p)) : nPoints;
        std::vector<std::pair<double, double>> part;
        for (int32_t k = std::max(from, 0); k < std::min(to, nPoints); ++k)
          part.emplace_back(le64d(b, pts + 16 * static_cast<size_t>(k)),
                            le64d(b, pts + 16 * static_cast<size_t>(k) + 8));
        r.parts.push_back(std::move(part));
      }
    }
    f.records.push_back(std::move(r));
    at = c + len;
  }
  return f;
}

// spset's centroid of one unit's rows (x, y in shape order, NaN = the row
// that opens a part): running sums in row order, missing terms counting 0.
std::pair<double, double> unitCentroid(const std::vector<double>& x, const std::vector<double>& y) {
  const size_t n = x.size();
  double sx = 0.0, sy = 0.0, cnt = 0.0;
  for (size_t j = 0; j < n; ++j) {
    const bool kept = !std::isnan(x[j]) && j > 0 && !std::isnan(x[j - 1]);
    if (kept) {
      sx += x[j];
      sy += y[j];
      cnt += 1.0;
    }
  }
  if (cnt == 0.0) return {kMissing, kMissing};
  const double mx = sx / cnt, my = sy / cnt;
  double numX = 0.0, numY = 0.0, den = 0.0;
  for (size_t j = 0; j < n; ++j) {
    const double x1 = x[j] - mx, y1 = y[j] - my;
    const double x2 = (j + 1 < n ? x[j + 1] : kMissing) - mx;
    const double y2 = (j + 1 < n ? y[j + 1] : kMissing) - my;
    const double xy = x1 * y2 - x2 * y1;
    if (std::isnan(xy)) continue;
    den += xy;
    const double tx = (x1 + x2) * xy, ty = (y1 + y2) * xy;
    if (!std::isnan(tx)) numX += tx;
    if (!std::isnan(ty)) numY += ty;
  }
  if (den == 0.0) return {kMissing, kMissing};
  return {numX / (3.0 * den) + mx, numY / (3.0 * den) + my};
}

// Mata's strofreal() default, %9.0g, as the shapefile header chars are written.
std::string strofreal(double v) {
  std::string s = eval::applyStataFmt(v, "%9.0g");
  const size_t a = s.find_first_not_of(' ');
  return a == std::string::npos ? std::string() : s.substr(a);
}

std::string baseNameOf(const std::string& p) {
  const size_t slash = p.find_last_of('/');
  return slash == std::string::npos ? p : p.substr(slash + 1);
}

// pathrmsuffix(): the name without its extension.
std::string withoutSuffix(const std::string& p) {
  const size_t slash = p.find_last_of('/');
  const size_t dot = p.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return p;
  return p.substr(0, dot);
}

std::optional<std::string> charOf(const SessionState& s, const std::string& var,
                                  const std::string& name) {
  for (const auto& c : s.characteristics)
    if (c.varname == var && c.charname == name) return c.value;
  return std::nullopt;
}

}  // namespace

ojson runSpshape2dta(const eval::ParsedCommand& parsed, SessionState& session) {
  const std::vector<std::string> words = quoteAwareWords(preCommaArgs(parsed.raw));
  if (words.empty()) return errorRc("filename required", 100);
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabSpshape2dta.known,
                                            kVocabSpshape2dta.unimplemented))
    return ojson(*err);
  if (words.size() > 1) return errorRc("invalid '" + words[1] + "'", 198);
  const std::string typed = dequote(words[0]);
  const bool replace = hasFlag(parsed.opts, "replace");
  const std::optional<std::string> saving = optStr(parsed.opts, "saving");

  const std::string stem = withoutSuffix(typed);
  const std::string shpTyped = stem + ".shp", dbfTyped = stem + ".dbf";
  const std::string shpPath = resolveUserPath(session, shpTyped);
  const std::string dbfPath = resolveUserPath(session, dbfTyped);
  if (!pathExists(shpPath)) return errorRc("file " + shpTyped + " not found", 601);
  if (!pathExists(dbfPath)) return errorRc("file " + dbfTyped + " not found", 601);

  std::string dbfDta, shpDta;
  if (!saving.has_value() || saving->empty()) {
    const std::string base = baseNameOf(stem);
    dbfDta = base + ".dta";
    shpDta = base + "_shp.dta";
  } else {
    if (saving->find('/') != std::string::npos) {
      ojson out = ojson::array();
      out.push_back(errorRc("invalid path\n    The translated shapefile must be saved to the "
                            "current directory",
                            601));
      return out;
    }
    dbfDta = *saving + ".dta";
    shpDta = *saving + "_shp.dta";
  }
  const std::string shpDtaPath = resolveUserPath(session, shpDta);
  const std::string dbfDtaPath = resolveUserPath(session, dbfDta);
  if (!replace) {
    if (pathExists(shpDtaPath)) return errorRc("file " + shpDta + " already exists", 602);
    if (pathExists(dbfDtaPath)) return errorRc("file " + dbfDta + " already exists", 602);
  }

  ojson out = ojson::array();
  out.push_back(textLine("  (importing .shp file)"));
  std::string why;
  std::optional<ShpFile> shp = readShp(shpPath, &why);
  if (!shp) {
    out.push_back(errorRc(shpTyped + ": " + why + "\ncould not import .shp file", 610));
    return out;
  }

  // NAME_shp.dta
  dtatable::Table st;
  st.timestamp = dtatable::nowStamp();
  st.sortedBy = {"_ID"};
  dtatable::Column cid{"_ID", "", "%12.0g", "", {}, {}, false, ""};
  dtatable::Column cx{"_X", "double", "%10.0g", "", {}, {}, false, ""};
  dtatable::Column cy{"_Y", "double", "%10.0g", "", {}, {}, false, ""};
  dtatable::Column ch{"rec_header", "strL", "%9s", "", {}, {}, true, ""};
  dtatable::Column co{"shape_order", "", "%12.0g", "", {}, {}, false, ""};
  std::vector<std::pair<double, double>> centroids;
  for (size_t r = 0; r < shp->records.size(); ++r) {
    const ShpRecord& rec = shp->records[r];
    const double id = static_cast<double>(r + 1);
    std::vector<double> ux, uy;
    double order = 0.0;
    auto row = [&](double x, double y) {
      cid.num.push_back(id);
      cx.num.push_back(x);
      cy.num.push_back(y);
      ch.str.push_back(order == 0.0 ? rec.header : std::string());
      co.num.push_back(++order);
      ux.push_back(x);
      uy.push_back(y);
    };
    if (rec.null || rec.parts.empty()) row(kMissing, kMissing);
    if (shp->type == 1) {
      // A point file: one row per point, no part-opening row; the centroid is
      // the point itself (spset's point branch).
      for (const auto& part : rec.parts)
        for (const auto& [x, y] : part) row(x, y);
      centroids.emplace_back(ux.back(), uy.back());
      continue;
    }
    for (const auto& part : rec.parts) {
      row(kMissing, kMissing);
      for (const auto& [x, y] : part) row(x, y);
    }
    centroids.push_back(unitCentroid(ux, uy));
  }
  cid.type = dtatable::integerType(cid.num).value_or("double");
  co.type = dtatable::integerType(co.num).value_or("double");
  st.cols = {cid, cx, cy, ch, co};
  if (shp->type == 1) {
    // StataBE's pt_shp.dta has no shape_order and no sort order
    // (tests/eval/golden/aer_geo_oracle.log: 4 variables, "Sorted by:" empty).
    st.cols.pop_back();
    st.sortedBy.clear();
  }
  {
    const char* boxNames[8] = {"shp_xmin", "shp_ymin", "shp_xmax", "shp_ymax",
                               "shp_zmin", "shp_zmax", "shp_mmin", "shp_mmax"};
    // the order StataBE's file lists them in
    st.chars.push_back({"_dta", "shp_num_records", std::to_string(shp->records.size())});
    for (int i : {7, 6, 5, 4, 3, 2, 1, 0}) st.chars.push_back({"_dta", boxNames[i], strofreal(shp->box[i])});
    st.chars.push_back({"_dta", "shp_type", std::to_string(shp->type)});
    st.chars.push_back({"_dta", "shp_version", std::to_string(shp->version)});
    st.chars.push_back({"_dta", "shp_code", std::to_string(shp->code)});
    st.chars.push_back({"_dta", "dta_shp_ver", "1"});
  }
  if (auto e = dtatable::write118(st, shpDtaPath)) {
    out.push_back(errorRc("file " + shpDta + " " + *e + "\ncould not import .shp file", 603));
    return out;
  }

  out.push_back(textLine("  (importing .dbf file)"));
  std::optional<dbase::DbfFile> dbf = dbase::readDbf(dbfPath, &why);
  if (!dbf) {
    cecon::native_unlink(shpDtaPath);
    out.push_back(errorRc("file " + dbfTyped + " " + why + "\ncould not import .dbf file", 610));
    return out;
  }

  // NAME.dta: the attributes, _ID = record number, and the centroids of the
  // units that have one (a shape with no attribute record is dropped).
  out.push_back(textLine("  (creating _ID spatial-unit id)"));
  out.push_back(textLine("  (creating _CX coordinate)"));
  out.push_back(textLine("  (creating _CY coordinate)"));
  dtatable::Table dt;
  dt.timestamp = st.timestamp;
  dt.sortedBy = {"_ID"};
  const size_t n = dbf->table.rows();
  dtatable::Column did{"_ID", "", "%12.0g", "Spatial-unit ID", {}, {}, false, ""};
  dtatable::Column dcx{"_CX", "double", "%10.0g", "x-coordinate of area centroid", {}, {}, false, ""};
  dtatable::Column dcy{"_CY", "double", "%10.0g", "y-coordinate of area centroid", {}, {}, false, ""};
  for (size_t i = 0; i < n; ++i) {
    did.num.push_back(static_cast<double>(i + 1));
    dcx.num.push_back(i < centroids.size() ? centroids[i].first : kMissing);
    dcy.num.push_back(i < centroids.size() ? centroids[i].second : kMissing);
  }
  did.type = dtatable::integerType(did.num).value_or("long");
  dt.cols = {did, dcx, dcy};
  for (auto& c : dbf->table.cols) dt.cols.push_back(std::move(c));
  // the order StataBE's file lists them in
  dt.chars = {{"_dta", "sp__CY", "_CY"},
              {"_dta", "sp__CX", "_CX"},
              {"_dta", "dbf_year", std::to_string(dbf->year)},
              {"_dta", "dbf_month", std::to_string(dbf->month)},
              {"_dta", "dbf_day", std::to_string(dbf->day)},
              {"_dta", "dbf_version", std::to_string(dbf->version)},
              {"_dta", "sp__coord_sys", "planar"},
              {"_dta", "sp__ver", "1"},
              {"_dta", "sp__ID", "_ID"},
              {"_dta", "sp__ID_var", "_ID"},
              {"_dta", "sp__shp_dta", shpDta}};
  if (auto e = dtatable::write118(dt, dbfDtaPath)) {
    cecon::native_unlink(shpDtaPath);
    out.push_back(errorRc("file " + dbfDta + " could not be opened", 603));
    return out;
  }
  out.push_back(textLine(""));
  out.push_back(textLine("  file " + shpDta + " created"));
  out.push_back(textLine("  file " + dbfDta + "     created"));

  // r(): what spset leaves (spset_return_chars; an empty macro is not stored).
  eval::replaceRClass(session.eval);
  const std::vector<std::pair<std::string, std::string>> r = {
      {"sp_id", "_ID"}, {"sp_id_var", "_ID"}, {"sp_ver", "1"},          {"sp_cx", "_CX"},
      {"sp_cy", "_CY"}, {"sp_coord_sys", "planar"}, {"sp_shp_dta", shpDta}};
  std::vector<std::string> names;
  for (const auto& [k, v] : r) {
    session.eval.rStrings.set(k, v);
    names.push_back(k);
  }
  eval::declareRPosted(session.eval, "spshape2dta", names);
  return out;
}

ojson runSpset(const eval::ParsedCommand& parsed, SessionState& session) {
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabSpset.known, kVocabSpset.unimplemented))
    return ojson(*err);
  const std::vector<std::string> words = quoteAwareWords(preCommaArgs(parsed.raw));
  if (!words.empty())
    return ojson(eval::refusedCommand("spset " + words[0], "spset_define_not_implemented"));

  if (hasFlag(parsed.opts, "clear")) {
    session.characteristics.erase(
        std::remove_if(session.characteristics.begin(), session.characteristics.end(),
                       [](const DtaCharacteristic& c) {
                         return c.varname == "_dta" && c.charname.rfind("sp__", 0) == 0;
                       }),
        session.characteristics.end());
    for (const char* v : {"_ID", "_CX", "_CY"}) (void)dispatch(std::string("capture drop ") + v, session);
    eval::replaceRClass(session.eval);
    eval::declareRPosted(session.eval, "spset", {});
    return silent();
  }

  // The query: validate the setting the data carry, show it, return it.
  if (!session.hasData()) return errorRc("no dataset in use", 3);
  const std::string id = charOf(session, "_dta", "sp__ID").value_or("");
  const std::string ver = charOf(session, "_dta", "sp__ver").value_or("");
  if (id.empty() || ver.empty()) return errorRc("data not spset", 459);
  if (ver != "1") return errorRc("Sp version invalid", 459);
  Datastore* ds = session.datastore();
  if (ds == nullptr) return errorRc("no dataset in use", 3);
  auto isNumericVar = [&](const std::string& v) {
    return ds->has(v) && ds->col(v).dtype != cecon::DType::Factor;
  };
  if (!ds->has(id)) return errorRc("variable " + id + " not found", 111);
  const std::string sys = charOf(session, "_dta", "sp__coord_sys").value_or("");
  const std::string dunit = charOf(session, "_dta", "sp__coord_sys_dunit").value_or("");
  if (!sys.empty()) {
    if (sys != "planar" && sys != "latlong") return errorRc(sys + ": invalid coordinate system", 459);
    if (!dunit.empty() && sys != "latlong")
      return errorRc(dunit + " invalid coordinate system distance unit for planar", 459);
    if (!dunit.empty() && dunit != "miles" && dunit != "kilometers")
      return errorRc(dunit + " invalid coordinate system distance unit", 459);
  }
  const std::string cxv = charOf(session, "_dta", "sp__CX").value_or("");
  const std::string cyv = charOf(session, "_dta", "sp__CY").value_or("");
  if (!cxv.empty()) {
    if (!isNumericVar(cxv)) return errorRc("variable _CX not found", 111);
    if (!isNumericVar(cyv)) return errorRc("variable _CY not found", 111);
  }
  std::string shpDta = charOf(session, "_dta", "sp__shp_dta").value_or("");
  if (!shpDta.empty()) {
    if (shpDta.find('/') != std::string::npos)
      return errorRc("_shp.dta not found\n    The translated shapefile must be in the current directory.",
                     601);
    if (withoutSuffix(shpDta) == shpDta) shpDta += ".dta";
    if (!pathExists(resolveUserPath(session, shpDta)))
      return errorRc("_shp.dta not found\n    The translated shapefile must be in the current directory.",
                     601);
  }
  // Data xtset on a panel variable are shown as a panel, after checks this
  // build does not make: refused by name rather than shown as a cross section.
  if (session.panelvar.has_value() && !session.panelvar->empty())
    return ojson(eval::refusedCommand("spset", "spset_panel_query_not_implemented"));

  ojson out = ojson::array();
  const std::string dbfDta = baseNameOf(session.currentFile());
  auto ralign = [](const std::string& s) { return std::string(16 - std::min<size_t>(16, s.size()), ' ') + s; };
  out.push_back(textLine(""));
  out.push_back(textLine(ralign("Sp dataset") + ": " + (dbfDta.empty() ? "<current>" : dbfDta)));
  out.push_back(textLine("Linked shapefile: " + (shpDta.empty() ? std::string("<none>") : shpDta)));
  out.push_back(textLine(ralign("Data") + ": Cross sectional"));
  out.push_back(textLine(ralign("Spatial-unit ID") + ": _ID" +
                         (id == "_ID" || id.empty() ? std::string() : " (equal to " + id + ")")));
  std::string coords = "<none>";
  if (sys == "latlong") coords = "_CY, _CX (latitude-and-longitude, " + dunit + ")";
  else if (!sys.empty()) coords = "_CX, _CY (planar)";
  out.push_back(textLine(ralign("Coordinates") + ": " + coords));
  ojson isid = dispatch("isid " + id, session);
  if (isid.is_array())
    for (const auto& b : isid)
      if (b.is_object() && b.value("type", std::string()) == "error") return b;
  if (isid.is_object() && isid.value("type", std::string()) == "error") return isid;

  eval::replaceRClass(session.eval);
  std::vector<std::string> names;
  const std::vector<std::pair<std::string, std::string>> r = {
      {"sp_id", charOf(session, "_dta", "sp__ID").value_or("")},
      {"sp_id_var", charOf(session, "_dta", "sp__ID_var").value_or("")},
      {"sp_ver", ver},
      {"sp_cx", cxv},
      {"sp_cy", cyv},
      {"sp_coord_sys", sys},
      {"sp_coord_sys_dunit", dunit},
      {"sp_shp_dta", charOf(session, "_dta", "sp__shp_dta").value_or("")}};
  for (const auto& [k, v] : r) {
    if (v.empty()) continue;
    session.eval.rStrings.set(k, v);
    names.push_back(k);
  }
  eval::declareRPosted(session.eval, "spset", names);
  return out;
}

}  // namespace piet::handlers
