// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// `xmlsave` / `xmluse` with doctype(dta) ([D] xmlsave): the dataset as Stata's
// XML "dta" document -- a header (format 113, LOHI, counts, data label, time
// stamp), the descriptors (types, variable order, sort, formats, value-label
// names), variable labels, characteristics, one <o> per observation with one
// <v> per variable, and the value-label tables. What StataBE 19.5 writes was
// read from the documents it saved for vs-stata bank cells 5a627ba2a7b8dcd2
// (auto) and 5d45e47d3743e6a2 (the kitchen-sink dataset): integers in full,
// a float with 15 decimals, a double with 25, missing values as `.`, `.a` ...,
// a label for .a under the long code of .a (2147483622). doctype(excel) is
// refused by name.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "data/missing.h"
#include "dta_table.h"
#include "file_command_support.h"
#include "io/win_compat.h"
#include "piet/cobra_runner.h"
#include "piet/datastore.h"
#include "piet/eval/errors.h"
#include "piet/handlers/io.h"
#include "piet/inrange_filter.h"
#include "piet/loops.h"
#include "piet/serset.h"
#include "piet/session_state.h"
#include "piet/user_paths.h"

namespace {

const piet::eval::OptVocab& kVocabXmlsave = piet::eval::registerOptVocab(
    {"xmlsave"}, {{"doctype", "replace"}, {"dtd", "legible"}, {}});
const piet::eval::OptVocab& kVocabXmluse = piet::eval::registerOptVocab(
    {"xmluse"},
    {{"doctype", "clear"},
     {"sheet", "cells", "datestring", "allstring", "firstrow", "missing", "nocompress"},
     {}});

}  // namespace

namespace piet::handlers {

using ojson = nlohmann::ordered_json;
using namespace file_command_detail;

namespace {

constexpr long long kLongMissing = 2147483621LL;  // the long code of `.`

std::string escapeXml(const std::string& s) {
  std::string o;
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '\'': o += "&apos;"; break;
      case '"': o += "&quot;"; break;
      default: o.push_back(c);
    }
  }
  return o;
}

std::string unescapeXml(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '&') {
      o.push_back(s[i]);
      continue;
    }
    const size_t semi = s.find(';', i);
    if (semi == std::string::npos) {
      o.push_back('&');
      continue;
    }
    const std::string ent = s.substr(i + 1, semi - i - 1);
    if (ent == "amp") o.push_back('&');
    else if (ent == "lt") o.push_back('<');
    else if (ent == "gt") o.push_back('>');
    else if (ent == "apos") o.push_back('\'');
    else if (ent == "quot") o.push_back('"');
    else if (!ent.empty() && ent[0] == '#') {
      const long cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? std::strtol(ent.c_str() + 2, nullptr, 16)
                                                                          : std::strtol(ent.c_str() + 1, nullptr, 10);
      if (cp < 0x80) o.push_back(static_cast<char>(cp));
      else if (cp < 0x800) {
        o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      } else {
        o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      }
    } else {
      o += "&" + ent + ";";
    }
    i = semi;
  }
  return o;
}

std::string missingText(double v) {
  const int kind = cecon::missing_kind(v);
  return kind == 0 ? std::string(".") : std::string(".") + static_cast<char>('a' + kind - 1);
}

std::string numberText(double v, const std::string& type) {
  if (std::isnan(v)) return missingText(v);
  char buf[512];
  if (type == "byte" || type == "int" || type == "long") std::snprintf(buf, sizeof buf, "%.0f", v);
  else if (type == "float") std::snprintf(buf, sizeof buf, "%.15f", static_cast<double>(static_cast<float>(v)));
  else std::snprintf(buf, sizeof buf, "%.25f", v);
  return buf;
}

ojson rcError(const std::string& message, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", message,
                                std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

// The text of every <tag ...>text</tag> (or attribute map) in document order.
struct Element {
  std::map<std::string, std::string> attrs;
  std::string text;
};

std::string attr(const Element& e, const char* key) {
  auto it = e.attrs.find(key);
  return it == e.attrs.end() ? std::string() : it->second;
}

std::vector<Element> elements(const std::string& doc, const std::string& tag, size_t from = 0,
                              size_t to = std::string::npos) {
  std::vector<Element> out;
  const std::string open = "<" + tag;
  size_t at = from;
  const size_t end = to == std::string::npos ? doc.size() : to;
  while ((at = doc.find(open, at)) != std::string::npos && at < end) {
    const char after = doc[at + open.size()];
    if (after != ' ' && after != '>' && after != '/') {
      at += open.size();
      continue;
    }
    const size_t gt = doc.find('>', at);
    if (gt == std::string::npos) break;
    Element e;
    const std::string head = doc.substr(at + open.size(), gt - at - open.size());
    for (size_t p = 0; p < head.size();) {
      const size_t eq = head.find('=', p);
      if (eq == std::string::npos) break;
      std::string key = head.substr(p, eq - p);
      key.erase(0, key.find_first_not_of(" \t\r\n"));
      const char q = head[eq + 1];
      const size_t close = head.find(q, eq + 2);
      if (close == std::string::npos) break;
      e.attrs[key] = unescapeXml(head.substr(eq + 2, close - eq - 2));
      p = close + 1;
    }
    const bool selfClosing = gt > 0 && doc[gt - 1] == '/';
    if (!selfClosing) {
      const std::string closeTag = "</" + tag + ">";
      const size_t c = doc.find(closeTag, gt);
      if (c == std::string::npos) break;
      e.text = doc.substr(gt + 1, c - gt - 1);
      at = c + closeTag.size();
    } else {
      at = gt + 1;
    }
    out.push_back(std::move(e));
  }
  return out;
}

std::string section(const std::string& doc, const std::string& tag) {
  const size_t a = doc.find("<" + tag + ">");
  const size_t b = doc.find("</" + tag + ">");
  if (a == std::string::npos || b == std::string::npos || b < a) return std::string();
  return doc.substr(a + tag.size() + 2, b - a - tag.size() - 2);
}

}  // namespace

ojson runXmlsave(const eval::ParsedCommand& parsed, SessionState& session) {
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabXmlsave.known, kVocabXmlsave.unimplemented))
    return ojson(*err);
  // `xmlsave filename [if] [in]` or `xmlsave [varlist] using filename [if] [in]`
  // ([D] xmlsave); the qualifiers are already split off into parsed.
  const std::vector<std::string> words = quoteAwareWords(parsed.argText);
  std::vector<std::string> varWords, fileWords;
  {
    bool sawUsing = false;
    for (const auto& w : words) {
      if (!sawUsing && w == "using") { sawUsing = true; continue; }
      (sawUsing ? fileWords : varWords).push_back(w);
    }
    if (!sawUsing) std::swap(varWords, fileWords);
  }
  if (fileWords.empty()) return rcError("invalid file specification", 198);
  if (fileWords.size() > 1) return rcError("invalid '" + fileWords[1] + "'", 198);
  const std::string doctype = optStr(parsed.opts, "doctype").value_or("dta");
  if (doctype == "excel")
    return ojson(eval::unsupportedOption("doctype", "xmlsave: doctype(excel) (an Excel XML workbook) "
                                                    "is not implemented; doctype(dta) is"));
  if (doctype != "dta") return rcError("doctype() must be dta or excel", 198);
  if (!session.hasData() || session.datastore() == nullptr) return ojson(eval::noDataLoaded());

  std::string spelling = dequote(fileWords[0]);
  {
    const size_t slash = spelling.find_last_of('/');
    const size_t dot = spelling.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) spelling += ".xml";
  }
  const std::string path = resolveUserPath(session, spelling);
  ojson out = ojson::array();
  if (pathExists(path)) {
    if (!hasFlag(parsed.opts, "replace")) return rcError("file " + spelling + " already exists", 602);
  } else if (hasFlag(parsed.opts, "replace")) {
    out.push_back(displayBlock("(file " + spelling + " not found)"));
  }

  Datastore* base = session.datastore();
  std::vector<std::string> names;
  if (varWords.empty()) {
    for (const auto& nm : base->names())
      if (!isHiddenColumn(nm)) names.push_back(nm);
  } else {
    std::string spec;
    for (const auto& w : varWords) spec += (spec.empty() ? "" : " ") + w;
    loops::VarlistExpandResult ex = loops::expandVarlist(spec, session);
    if (ex.isError) return ex.error;
    for (const auto& nm : ex.tokens)
      if (std::find(names.begin(), names.end(), nm) == names.end()) names.push_back(nm);
  }
  // [if] [in]: the observations come from a filtered copy; names, formats
  // and labels stay the session's.
  Datastore* ds = base;
  std::unique_ptr<Datastore> filtered;
  if ((parsed.ifExpr && !parsed.ifExpr->empty()) || (parsed.inRange && !parsed.inRange->empty())) {
    InRangeFilterResult fr;
    try {
      fr = applyIfAndInFilter(session, base->path(), parsed.ifExpr, parsed.inRange);
    } catch (const CobraError& ce) {
      return ojson(eval::engineError(cobraErrorMessage(ce), ce.code));
    }
    if (!fr.ok) return inRangeRejectError(fr, parsed.inRange.value_or(std::string()), "xmlsave");
    filtered = std::make_unique<Datastore>(fr.dataPath);
    ds = filtered.get();
  }
  std::vector<std::string> types;
  for (const auto& nm : names) {
    types.push_back(serset::storageType(session, *base, nm));
    if (types.back() == "strL")
      return ojson(eval::unsupportedOption("strL", "xmlsave: the strL variable " + nm +
                                                       " cannot be written to an XML dta document"));
  }
  std::ostringstream x;
  x << "<?xml version=\"1.0\" encoding=\"US-ASCII\" standalone=\"yes\"?>\n<dta>\n<header>\n"
    << "<ds_format>113</ds_format>\n<byteorder>LOHI</byteorder>\n<filetype>1</filetype>\n"
    << "<nvar>" << names.size() << "</nvar>\n<nobs>" << ds->nRows() << "</nobs>\n"
    << "<data_label>" << escapeXml(session.dataLabel) << "</data_label>\n"
    << "<time_stamp>" << dtatable::nowStamp() << "</time_stamp>\n</header>\n<descriptors>\n<typelist>\n";
  for (size_t i = 0; i < names.size(); ++i)
    x << "<type varname='" << escapeXml(names[i]) << "'>" << types[i] << "</type>\n";
  x << "</typelist>\n<varlist>\n";
  for (const auto& nm : names) x << "<variable varname='" << escapeXml(nm) << "'/>\n";
  x << "</varlist>\n<srtlist>\n";
  {
    // The sort order holds while its leading variables are all written.
    std::istringstream sorted(base->sortedBy());
    std::string v;
    while (sorted >> v && std::find(names.begin(), names.end(), v) != names.end())
      x << "<sort varname='" << escapeXml(v) << "'/>\n";
  }
  x << "</srtlist>\n<fmtlist>\n";
  for (const auto& nm : names)
    x << "<fmt varname='" << escapeXml(nm) << "'>" << session.displayFormat(base->varinfo(nm)) << "</fmt>\n";
  x << "</fmtlist>\n<lbllist>\n";
  for (const auto& nm : names) {
    auto lv = session.varLblname.find(nm);
    x << "<lblname varname='" << escapeXml(nm) << "'>"
      << (lv == session.varLblname.end() ? std::string() : escapeXml(lv->second)) << "</lblname>\n";
  }
  x << "</lbllist>\n</descriptors>\n<variable_labels>\n";
  for (const auto& nm : names) {
    auto vm = session.varMeta.find(nm);
    const std::string lab =
        vm != session.varMeta.end() && vm->second.label.has_value() ? *vm->second.label : std::string();
    x << "<vlabel varname='" << escapeXml(nm) << "'>" << escapeXml(lab) << "</vlabel>\n";
  }
  x << "</variable_labels>\n<expansion>\n";
  // Stata lists characteristics in the reverse of the order a .dta stores them
  // (bank 5a627ba2a7b8dcd2: auto's note1, note0, _lang_list, _lang_c), and
  // characteristics holds the file's order.
  for (auto it = session.characteristics.rbegin(); it != session.characteristics.rend(); ++it)
    x << "<char name='" << escapeXml(it->charname) << "' vname='" << escapeXml(it->varname) << "'>"
      << escapeXml(it->value) << "</char>\n";
  x << "</expansion>\n<data>\n";
  std::vector<const cecon::Column*> cols;
  for (const auto& nm : names) cols.push_back(&ds->col(nm));
  for (int64_t r = 0; r < ds->nRows(); ++r) {
    x << "<o>\n";
    for (size_t i = 0; i < names.size(); ++i) {
      const cecon::Column& col = *cols[i];
      std::string cell;
      if (col.dtype == cecon::DType::Factor) {
        const int32_t code = col.codes()[r];
        cell = code < 0 ? std::string() : escapeXml(col.levels[static_cast<size_t>(code)]);
      } else {
        cell = numberText(col.f64()[r], types[i]);
      }
      x << "<v>" << cell << "</v>\n";
    }
    x << "</o>\n";
  }
  x << "</data>\n<value_labels>\n";
  for (const auto& [set, defs] : session.labelDefs) {
    std::vector<std::pair<long long, std::string>> entries;
    for (const auto& [code, text] : defs) {
      long long value = 0;
      if (code.size() == 2 && code[0] == '.' && code[1] >= 'a' && code[1] <= 'z') {
        value = kLongMissing + (code[1] - 'a' + 1);
      } else {
        char* end = nullptr;
        const double d = std::strtod(code.c_str(), &end);
        if (end == code.c_str() || d != std::floor(d)) continue;
        value = static_cast<long long>(d);
      }
      entries.emplace_back(value, text);
    }
    std::sort(entries.begin(), entries.end());
    x << "<vallab name='" << escapeXml(set) << "'>\n";
    for (const auto& [value, text] : entries)
      x << "<label value='" << value << "'>" << escapeXml(text) << "</label>\n";
    x << "</vallab>\n";
  }
  x << "</value_labels>\n</dta>\n";
  {
    std::ofstream f(cecon::to_native_path(path), std::ios::binary | std::ios::trunc);
    if (!f) return rcError("file " + spelling + " could not be opened", 603);
    const std::string doc = x.str();
    f.write(doc.data(), static_cast<std::streamsize>(doc.size()));
  }
  out.push_back(displayBlock("file " + spelling + " saved"));
  return out;
}

ojson runXmluse(const eval::ParsedCommand& parsed, SessionState& session) {
  if (auto err = eval::rejectUnknownOptions(parsed.opts, kVocabXmluse.known, kVocabXmluse.unimplemented))
    return ojson(*err);
  const std::vector<std::string> words = quoteAwareWords(preCommaArgs(parsed.raw));
  if (words.empty()) return rcError("invalid file specification", 198);
  if (words.size() > 1) return rcError("invalid '" + words[1] + "'", 198);
  std::string spelling = dequote(words[0]);
  {
    const size_t slash = spelling.find_last_of('/');
    const size_t dot = spelling.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) spelling += ".xml";
  }
  const std::string path = resolveUserPath(session, spelling);
  if (!pathExists(path)) return rcError("file " + spelling + " not found", 601);
  if (!hasFlag(parsed.opts, "clear") && session.hasData() && session.datasetChanged)
    return rcError("no; dataset in memory has changed since last saved", 4);
  std::string doc;
  {
    std::ifstream in(cecon::to_native_path(path), std::ios::binary);
    doc.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }
  const std::string doctype = optStr(parsed.opts, "doctype").value_or("");
  const bool isDta = doc.find("<dta>") != std::string::npos;
  if (doctype == "excel" || (!isDta && doctype.empty()))
    return ojson(eval::unsupportedOption("doctype", "xmluse: Excel XML workbooks (doctype(excel)) "
                                                    "are not read by this build; doctype(dta) is"));
  if (!isDta) return rcError("file " + spelling + " is not an XML dta document", 610);

  dtatable::Table t;
  const std::string header = section(doc, "header");
  t.dataLabel = unescapeXml(section(header, "data_label"));
  t.timestamp = unescapeXml(section(header, "time_stamp"));
  const std::string desc = section(doc, "descriptors");
  const std::vector<Element> types = elements(section(desc, "typelist"), "type");
  std::map<std::string, std::string> fmt, lbl, vlab;
  for (const Element& e : elements(section(desc, "fmtlist"), "fmt")) fmt[attr(e, "varname")] = e.text;
  for (const Element& e : elements(section(desc, "lbllist"), "lblname"))
    lbl[attr(e, "varname")] = unescapeXml(e.text);
  for (const Element& e : elements(section(doc, "variable_labels"), "vlabel"))
    vlab[attr(e, "varname")] = unescapeXml(e.text);
  for (const Element& e : elements(section(desc, "srtlist"), "sort")) t.sortedBy.push_back(attr(e, "varname"));
  for (const Element& e : types) {
    dtatable::Column c;
    c.name = attr(e, "varname");
    c.type = e.text;
    c.format = fmt[c.name];
    c.label = vlab[c.name];
    c.valueLabel = lbl[c.name];
    t.cols.push_back(std::move(c));
  }
  for (const Element& e : elements(section(doc, "expansion"), "char"))
    t.chars.push_back({attr(e, "vname"), attr(e, "name"), unescapeXml(e.text)});
  const std::string data = section(doc, "data");
  for (const Element& o : elements(data, "o")) {
    const std::vector<Element> vs = elements(o.text, "v");
    for (size_t i = 0; i < t.cols.size(); ++i) {
      dtatable::Column& c = t.cols[i];
      const std::string text = i < vs.size() ? unescapeXml(vs[i].text) : std::string();
      if (c.isString()) {
        c.str.push_back(text);
      } else if (!text.empty() && text[0] == '.' &&
                 (text.size() == 1 || (text.size() == 2 && text[1] >= 'a' && text[1] <= 'z'))) {
        c.num.push_back(cecon::stata_missing(text.size() == 1 ? 0 : text[1] - 'a' + 1));
      } else {
        c.num.push_back(std::strtod(text.c_str(), nullptr));
      }
    }
  }
  for (const Element& v : elements(section(doc, "value_labels"), "vallab")) {
    dtatable::ValueLabel vl;
    vl.name = attr(v, "name");
    for (const Element& l : elements(v.text, "label"))
      vl.map[static_cast<int32_t>(std::strtoll(attr(l, "value").c_str(), nullptr, 10))] = unescapeXml(l.text);
    t.valueLabels.push_back(std::move(vl));
  }
  if (auto e = dtatable::loadIntoSession(t, session, "xmluse"); !e.is_null()) return e;
  // c(filename) names the document, and the data count as changed (StataBE:
  // "Contains data from out.xml" with r(changed) 1, bank 5d45e47d3743e6a2).
  session.setCurrentFile(path, false);
  session.datasetChanged = true;
  ojson out = ojson::array();
  if (!t.dataLabel.empty()) out.push_back(displayBlock("(" + t.dataLabel + ")"));
  return out;
}

}  // namespace piet::handlers
