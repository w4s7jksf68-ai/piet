// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Mark E. Schaffer's egranger 1.0.6 (SSC, 03 Jan 2023), implemented with
// CoBrA's time-series operators and regressions. See the sample rules below.
#include "egranger.h"
#include "piet/handlers/estimation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>

#include "core/collinear.h"
#include "estimation_internal.h"
#include "estimator_command_support.h"
#include "piet/handlers/results.h"
#include "piet/handlers/variables.h"
#include "piet/inrange_filter.h"
#include "piet/mutation_result.h"
#include "utility/utility_support.h"

namespace piet::handlers {
InRangeFilterResult applyIfAndInFilterKeepingIndex(SessionState&, const std::string&,
    const std::optional<std::string>&, const std::optional<std::string>&, std::string*);

namespace {
using namespace est_detail;

// J. G. MacKinnon, Critical Values for Cointegration Tests (2010), QED
// Working Paper 1227, Tables 2–4. Each series count has 1%, 5%, 10% rows,
// with four coefficients in ascending powers of 1/T. The test includes y
// in the series count. Schaffer uses T = N1 - 1 even with augmentation.
std::array<double, 3> criticalValues(int degree, size_t series, int64_t n1) {
  static constexpr double surface[3][11][3][4] = {
      {  // constant
          {{-3.89644, -10.9519, -22.527, 0},
           {-3.33613, -6.1101, -6.823, 0},
           {-3.04445, -4.2412, -2.72, 0}},  // 2
          {{-4.29374, -14.4354, -33.195, 47.433},
           {-3.74066, -8.5631, -10.852, 27.982},
           {-3.45218, -6.2143, -3.718, 0}},  // 3
          {{-4.64332, -18.1031, -37.972, 0},
           {-4.096, -11.2349, -11.175, 0},
           {-3.8102, -8.3931, -4.137, 0}},  // 4
          {{-4.95756, -21.8883, -45.142, 0},
           {-4.41519, -14.0406, -12.575, 0},
           {-4.13157, -10.7417, -3.784, 0}},  // 5
          {{-5.24568, -25.6688, -57.737, 88.639},
           {-4.70693, -16.9178, -17.492, 60.007},
           {-4.42501, -13.1875, -5.104, 27.877}},  // 6
          {{-5.51233, -29.576, -69.398, 164.295},
           {-4.97684, -19.9021, -22.045, 110.761},
           {-4.69648, -15.7315, -6.922, 67.721}},  // 7
          {{-5.76202, -33.5258, -82.189, 256.289},
           {-5.22924, -23.0023, -24.646, 144.479},
           {-4.95007, -18.3959, -7.344, 94.872}},  // 8
          {{-5.99742, -37.6572, -87.365, 248.316},
           {-5.46697, -26.2057, -26.627, 176.382},
           {-5.18897, -21.1377, -9.484, 172.704}},  // 9
          {{-6.22103, -41.7154, -102.68, 389.33},
           {-5.69244, -29.4521, -30.994, 251.016},
           {-5.41533, -24.0006, -7.514, 163.049}},  // 10
          {{-6.43377, -46.0084, -106.809, 352.752},
           {-5.90714, -32.8336, -30.275, 249.994},
           {-5.63086, -26.9693, -4.083, 151.427}},  // 11
          {{-6.6379, -50.2095, -124.156, 579.622},
           {-6.11279, -36.2681, -32.505, 314.802},
           {-5.83724, -29.9864, -2.686, 184.116}},  // 12
      },
      {  // constant and linear trend
          {{-4.32762, -15.4387, -35.679, 0},
           {-3.78057, -9.5106, -12.074, 0},
           {-3.49631, -7.0815, -7.538, 21.892}},  // 2
          {{-4.66305, -18.7688, -49.793, 104.244},
           {-4.1189, -11.8922, -19.031, 77.332},
           {-3.83511, -9.0723, -8.504, 35.403}},  // 3
          {{-4.9694, -22.4694, -52.599, 51.314},
           {-4.42871, -14.5876, -18.228, 39.647},
           {-4.14633, -11.25, -9.873, 54.109}},  // 4
          {{-5.25276, -26.2183, -59.631, 50.646},
           {-4.71537, -17.3569, -22.66, 91.359},
           {-4.43422, -13.6078, -10.238, 76.781}},  // 5
          {{-5.51727, -29.976, -75.222, 202.253},
           {-4.98228, -20.305, -25.224, 132.03},
           {-4.70233, -16.1253, -9.836, 94.272}},  // 6
          {{-5.76537, -33.9165, -84.312, 245.394},
           {-5.23299, -23.3328, -28.955, 182.342},
           {-4.95405, -18.7352, -10.168, 120.575}},  // 7
          {{-6.00003, -37.8892, -96.428, 335.92},
           {-5.46971, -26.4771, -31.034, 220.165},
           {-5.19183, -21.4328, -10.726, 157.955}},  // 8
          {{-6.22288, -41.9496, -109.881, 466.068},
           {-5.69447, -29.7152, -33.784, 273.002},
           {-5.41738, -24.2882, -8.584, 169.891}},  // 9
          {{-6.43551, -46.1151, -120.814, 566.823},
           {-5.90887, -33.0251, -37.208, 346.189},
           {-5.63255, -27.2042, -6.792, 177.666}},  // 10
          {{-6.63894, -50.4287, -128.997, 642.781},
           {-6.11404, -36.461, -36.246, 348.554},
           {-5.8385, -30.1995, -5.163, 210.338}},  // 11
          {{-6.83488, -54.7119, -139.8, 736.376},
           {-6.31127, -39.9676, -37.021, 406.051},
           {-6.0365, -33.2381, -6.606, 317.776}},  // 12
      },
      {  // constant, linear and quadratic trends
          {{-4.69276, -20.2284, -64.919, 88.884},
           {-4.15387, -13.3114, -28.402, 72.741},
           {-3.87346, -10.4637, -17.408, 66.313}},  // 2
          {{-4.99071, -23.5873, -76.924, 184.782},
           {-4.45311, -15.7732, -32.316, 122.705},
           {-4.1728, -12.4909, -17.912, 83.285}},  // 3
          {{-5.2678, -27.2836, -78.971, 137.871},
           {-4.73244, -18.4833, -31.875, 111.817},
           {-4.45268, -14.7199, -17.969, 101.92}},  // 4
          {{-5.52826, -30.9051, -92.49, 248.096},
           {-4.99491, -21.236, -37.685, 194.208},
           {-4.71587, -17.082, -18.631, 136.672}},  // 5
          {{-5.77379, -34.701, -105.937, 393.991},
           {-5.24217, -24.2177, -39.153, 232.528},
           {-4.96397, -19.6064, -18.858, 174.919}},  // 6
          {{-6.00609, -38.7383, -108.605, 365.208},
           {-5.47664, -27.3005, -39.498, 246.918},
           {-5.19921, -22.2617, -17.91, 208.494}},  // 7
          {{-6.22758, -42.7154, -119.622, 421.395},
           {-5.69983, -30.4365, -44.3, 345.48},
           {-5.4232, -24.9686, -19.688, 274.462}},  // 8
          {{-6.43933, -46.7581, -136.691, 651.38},
           {-5.91298, -33.7584, -42.686, 346.629},
           {-5.63704, -27.8965, -13.88, 236.975}},  // 9
          {{-6.64235, -50.9783, -145.462, 752.228},
           {-6.11753, -37.056, -48.719, 473.905},
           {-5.84215, -30.8119, -14.938, 316.006}},  // 10
          {{-6.83743, -55.2861, -152.651, 792.577},
           {-6.31396, -40.5507, -46.771, 487.185},
           {-6.03921, -33.895, -9.122, 285.164}},  // 11
          {{-7.02582, -59.6037, -166.368, 989.879},
           {-6.50353, -44.0797, -47.242, 543.889},
           {-6.22941, -36.9673, -10.868, 418.414}},  // 12
      },
  };
  const double t = static_cast<double>(n1 - 1);
  std::array<double, 3> cv{};
  for (size_t i = 0; i < cv.size(); ++i) {
    const auto& b = surface[degree][series - 2][i];
    cv[i] = b[0] + b[1] / t + b[2] / (t * t) + b[3] / (t * t * t);
  }
  return cv;
}

struct Options {
  int lags = 0;
  int degree = 0;
  bool regress = false;
  bool ecm = false;
};

std::optional<ojson> readOptions(const eval::ParsedCommand& parsed, Options& opt) {
  // SSC syntax: TRend QTRend Lags(int 0) REGress ecm.
  static const std::vector<e3::OptSpec> specs = {
      {"trend", 2, false}, {"qtrend", 3, false}, {"lags", 1, true},
      {"regress", 3, false}, {"ecm", 3, false}};
  std::set<int> seen;
  for (const auto& [key, value] : parsed.opts) {
    const int i = e3::matchOpt(specs, key);
    if (i < 0) return e3::rcError("option " + key + " not allowed", 198);
    if (specs[i].takesArg == value.isBool || !seen.insert(i).second)
      return e3::rcError("invalid option " + key, 198);
    if (i == 0) opt.degree = std::max(opt.degree, 1);
    if (i == 1) opt.degree = 2;
    if (i == 2) {
      double k = 0;
      if (!utility_detail::parseStrictDouble(trimM4(value.strValue), &k) || !std::isfinite(k) ||
          k != std::floor(k) || k < 0 || k > std::numeric_limits<int>::max())
        return e3::rcError("lags() must be a nonnegative integer", 198);
      opt.lags = static_cast<int>(k);
    }
    if (i == 3) opt.regress = true;
    if (i == 4) opt.ecm = true;
  }
  return std::nullopt;
}

// Use the same tsunab grammar as Stata varlist(ts), including ranges,
// abbreviations, numlists and composed operators. Keep its local private.
std::optional<ojson> expandSeries(SessionState& session, const std::string& text,
                                  std::vector<std::string>& terms) {
  std::string slot = "__egvars";
  for (int i = 0; session.eval.locals.find(slot); ++i) slot = "__egvars" + std::to_string(i);
  eval::ParsedCommand unab;
  unab.argText = slot + " : " + text;
  const auto res = runTsunab(unab, session);
  const auto expanded = session.eval.locals.get(slot, "");
  session.eval.locals.erase(slot);
  if (auto e = e3::firstError(res)) return e;
  terms = utility_detail::splitWs(expanded);
  return std::nullopt;
}

struct Levels {
  int64_t n = 0;
  std::string residualFrame;
  ojson table;
};

// SSC runs _rmcoll on the full frame, including the dependent variable.
// Ordinary regress can still omit columns that coincide inside if/in.
bool fullRankLevels(const Datastore& data, const std::vector<std::string>& cols,
                    const std::string& time, double origin, int degree, bool floatSquare) {
  std::vector<const double*> series;
  for (const auto& col : cols) series.push_back(data.col(col).f64());
  const double* t = degree ? data.col(time).f64() : nullptr;
  std::vector<int64_t> rows;
  for (int64_t i = 0; i < data.nRows(); ++i) {
    if ((!t || std::isfinite(t[i])) &&
        std::all_of(series.begin(), series.end(), [i](const double* col) { return std::isfinite(col[i]); }))
      rows.push_back(i);
  }
  const auto k = static_cast<int>(cols.size()) + degree + 1;
  const auto n = static_cast<int64_t>(rows.size());
  if (n < k) return false;
  std::vector<double> design(static_cast<size_t>(n) * k, 1.0);
  for (size_t j = 0; j < series.size(); ++j)
    for (int64_t i = 0; i < n; ++i) design[(j + 1) * n + i] = series[j][rows[i]];
  if (degree) {
    const auto offset = (series.size() + 1) * n;
    for (int64_t i = 0; i < n; ++i) {
      const double trend = std::round(t[rows[i]] - origin);
      design[offset + i] = trend;
      if (degree == 2) design[offset + n + i] = floatSquare ? static_cast<float>(trend * trend) : trend * trend;
    }
  }
  const auto keep = cecon::collinear_keep_mask(design.data(), n, k);
  return std::all_of(keep.begin(), keep.end(), [](char admitted) { return admitted != 0; });
}

// The first regression is private. Compute the TS columns on the full time
// axis first and keep original row numbers through the qualifier filter.
// The later regression needs missing residuals at every excluded date.
std::optional<ojson> fitLevels(SessionState& session, const eval::ParsedCommand& parsed,
                               const std::vector<std::string>& series, const Options& opt,
                               bool replace, Levels& out) {
  SessionState::ResidentSuspend stateless(session);
  const auto head = *session.currentHbin();
  const auto nrows = session.datastore()->nRows();
  std::vector<std::string> cols = series;
  ojson err;
  auto ts = tsVarlistFrameM4(session, cols, err);
  if (!ts) return err;
  if (!ts->empty()) session.noteProjectionScratch(*ts);
  const std::string base = ts->empty() ? head : *ts;
  std::string index;
  const auto selection = applyIfAndInFilterKeepingIndex(session, base, parsed.ifExpr,
                                                         parsed.inRange, &index);
  if (!selection.ok) return inRangeRejectError(selection, parsed.inRange.value_or(""), "egranger");
  std::string frame = selection.dataPath;
  if (frame != base) session.noteProjectionScratch(frame);

  const std::string& time = *session.timevar;
  double origin = std::numeric_limits<double>::infinity();
  std::vector<int64_t> rows;
  std::string trend = "__piet_egt";
  {
    Datastore ds(frame);
    while (opt.degree && (ds.has(trend) || ds.has(trend + "2"))) trend += "_";
    std::vector<const double*> values;
    for (const auto& col : cols) {
      if (!ds.has(col)) return e3::rcError("variable " + col + " not found", 111);
      if (ds.dtype(col) != "f64") return e3::rcError("string variables not allowed", 109);
      values.push_back(ds.col(col).f64());
    }
    const auto* t = ds.col(time).f64();
    const auto* g = session.panelvar && !session.panelvar->empty()
                        ? ds.col(*session.panelvar).f64() : nullptr;
    double panel = std::nan("");
    for (int64_t r = 0; r < ds.nRows(); ++r) {
      // _ts, onepanel checks if/in before marksample removes missing series.
      if (g && !std::isnan(g[r])) {
        if (!std::isnan(panel) && panel != g[r])
          return e3::rcError("sample may not include multiple panels", 459);
        panel = g[r];
      }
      if (!std::isfinite(t[r]) || std::any_of(values.begin(), values.end(),
                                               [r](const double* v) { return !std::isfinite(v[r]); }))
        continue;
      origin = std::min(origin, t[r]);
      rows.push_back(r);
    }
  }
  out.n = static_cast<int64_t>(rows.size());
  if (!out.n) return e3::rcError("no observations", 2000);
  const bool floatSquare = session.defaultStorageType == "float";
  if (!fullRankLevels(Datastore(base), cols, time, origin, opt.degree, floatSquare))
    return e3::rcError("perfect collinearity in specified variables", 198);
  if (opt.lags >= out.n) return e3::rcError("number of lags exceeds number of observations", 198);

  std::vector<std::string> labels = series;
  if (opt.degree) {
    const std::string next = nextPathM4(session.workdir(), "egtrend");
    session.noteProjectionScratch(next);
    std::vector<std::string> args = {"eval", "--data", frame, "--gen",
        trend + "=round(" + time + "-(" + utility_detail::numCell(origin) + "),1)"};
    cols.push_back(trend);
    labels.push_back("_trend");
    if (opt.degree == 2) {
      const std::string square = trend + "*" + trend;
      args.insert(args.end(), {"--gen", trend + "2=" +
          (floatSquare ? "float(" + square + ")" : square)});
      cols.push_back(trend + "2");
      labels.push_back("_trend^2");
    }
    args.insert(args.end(), {"--out", next});
    (void)runCobraJsonM4(args);
    frame = next;
  }
  const std::vector<std::string> x(cols.begin() + 1, cols.end());
  std::vector<std::string> args = {"feols", "--data", frame, "--y", cols.front(),
      "--x", joinCommaM4(x), "--keepif", time + "<.", "--regress-exact-fit", "--tidy"};
  const auto level = appendFitLevel({}, session.level, args);
  const ojson raw = runCobraJsonM4(args);
  if (raw.value("n_obs", int64_t{0}) != out.n)
    return engineErrorBlockM4("egranger: levels regression sample mismatch");
  out.table = cobraToEstimationM4(raw, "feols", &session);
  out.table["depvar"] = series.front();
  out.table["noheader"] = true;
  if (level && *level != 95) out.table["level"] = *level;

  // Evaluate y - xb with the fitted doubles, including the constant. Read
  // generated variables from the fit frame so trend storage agrees exactly.
  Datastore ds(frame);
  const double* rowId = index.empty() ? nullptr : ds.col(index).f64();
  const double* y = ds.col(cols.front()).f64();
  std::vector<std::pair<const double*, double>> slopes;
  double constant = std::nan("");
  for (auto& coef : out.table["coeftable"]) {
    const auto name = coef.value("name", "");
    if (!coef["b"].is_number()) return engineErrorBlockM4("egranger: undefined coefficient");
    const double b = coef["b"].get<double>();
    if (name == "(intercept)" || name == "_cons") {
      constant = b;
      continue;
    }
    const auto it = std::find(cols.begin() + 1, cols.end(), name);
    if (it == cols.end()) return engineErrorBlockM4("egranger: unexpected coefficient " + name);
    slopes.emplace_back(ds.col(name).f64(), b);
    coef["name"] = labels[it - cols.begin()];
  }
  if (!std::isfinite(constant))
    return e3::rcError("perfect collinearity in specified variables", 198);
  std::vector<std::string> cells(static_cast<size_t>(nrows));
  for (int64_t r : rows) {
    const auto i = rowId ? static_cast<int64_t>(rowId[r]) - 1 : r;
    if (i < 0 || i >= nrows) return engineErrorBlockM4("egranger: invalid sample index");
    double xb = constant;
    for (const auto& [v, b] : slopes) xb += v[r] * b;
    cells[i] = utility_detail::numCell(y[r] - xb);
  }
  return utility_detail::writeColumn(session, head, "_egresid", cells, "f64", !replace,
                                      &out.residualFrame);
}

// The test uses only the residual series. In the 1.0.6 ECM there is no
// second if/in restriction: L._egresid carries the first-step restriction
// one date forward. D.x starts at lag zero; D.y starts at lag one.
std::optional<ojson> secondSpec(SessionState& session, const std::vector<std::string>& series,
                                const Options& opt, eval::ParsedCommand& fit) {
  fit.cmd = "regress";
  const auto diff = [](int k) {
    return k == 0 ? std::string("D.") : k == 1 ? std::string("LD.") :
                                                "L" + std::to_string(k) + "D.";
  };
  if (!opt.ecm) {
    fit.opts.emplace_back("noconstant", eval::OptValue::ofBool(true));
    fit.varlist = {"D._egresid", "L._egresid"};
    for (int k = 1; k <= opt.lags; ++k) fit.varlist.push_back(diff(k) + "_egresid");
    return std::nullopt;
  }
  std::string terms = "D." + series.front();
  for (size_t j = 1; j < series.size(); ++j)
    for (int k = 0; k <= opt.lags; ++k) terms += " " + diff(k) + series[j];
  for (int k = 1; k <= opt.lags; ++k) terms += " " + diff(k) + series.front();
  if (auto e = expandSeries(session, terms, fit.varlist)) return e;
  fit.varlist.push_back("L._egresid");
  return std::nullopt;
}

// The temporary frame must remain private on a failed second step. The
// ordinary regression's sample installer can advance the head again.
struct ResidualFrame {
  SessionState& session;
  std::string before;
  bool changed;
  SessionState::ScratchPin pin;
  bool committed = false;
  explicit ResidualFrame(SessionState& s)
      : session(s), before(*s.currentHbin()), changed(s.datasetChanged), pin(s, {before}) {}
  ~ResidualFrame() {
    if (!committed) {
      session.load(before);
      session.datasetChanged = changed;
    }
  }
};

ojson estimate(const eval::ParsedCommand& parsed, SessionState& session) {
  if (!session.hasData()) return eval::noDataLoaded();
  Options opt;
  if (auto e = readOptions(parsed, opt)) return *e;
  std::vector<std::string> series;
  if (auto e = expandSeries(session, parsed.argText, series)) return *e;
  if (series.size() < 2) return e3::rcError("too few variables specified", 102);
  if (series.size() > 12)
    return e3::rcError("critical values not available for more than 12 cointegrating series", 198);
  if (!session.timevar || session.timevar->empty())
    return e3::rcError("time variable not set, use tsset varname ...", 111);
  if (std::set<std::string>(series.begin(), series.end()).size() != series.size())
    return e3::rcError("perfect collinearity in specified variables", 198);
  // Replacing a column the fit itself reads would change the second model.
  if (*session.timevar == "_egresid" || session.panelvar == "_egresid" ||
      std::any_of(series.begin(), series.end(), [](const std::string& term) {
        return term.substr(term.rfind('.') + 1) == "_egresid";
      }))
    return e3::rcError("_egresid is reserved for the first-step residuals", 198);
  const bool replace = session.datastore()->has("_egresid");
  Levels first;
  if (auto e = fitLevels(session, parsed, series, opt, replace, first)) return *e;
  eval::ParsedCommand fit;
  if (auto e = secondSpec(session, series, opt, fit)) return *e;
  ResidualFrame frame(session);
  session.load(first.residualFrame);
  ojson second = runRegress(fit, session);
  if (auto e = e3::firstError(second)) return *e;
  const auto n2 = second.at("n_obs").get<int64_t>();
  const std::string title = opt.ecm ? "Engle-Granger 2-step ECM" : "Engle-Granger test regression";
  std::ostringstream text;
  if (replace) text << "Replacing variable _egresid...\n";
  if (opt.ecm) text << title << " estimation";
  else text << (opt.lags ? "Augmented " : "") << "Engle-Granger test for cointegration";
  text << "\nN (1st step) = " << first.n << (opt.ecm ? "    N (2nd step) = " : "    N (test) = ") << n2;
  if (opt.lags) text << "    Number of lags = " << opt.lags;
  if (opt.degree) text << "\n1st step includes " << (opt.degree == 2 ? "quadratic" : "linear") << " trend";

  if (!opt.ecm) {
    // One restriction: sign(b)*sqrt(F) = b / se(b), with the OLS residual df.
    double z = std::nan("");
    for (const auto& row : second.at("coeftable")) {
      if (row.value("name", "") == "L._egresid" && row.at("b").is_number() &&
          row.at("se").is_number() && row.at("se").get<double>() > 0)
        z = row.at("b").get<double>() / row.at("se").get<double>();
    }
    if (!std::isfinite(z)) {
      clearEResults(session);
      return e3::rcError("egranger: lagged residual test statistic is undefined", 498);
    }
    const auto cv = criticalValues(opt.degree, series.size(), first.n);
    e3::setEScalarOnFit(session, "Zt", z);
    e3::setEScalarOnFit(session, "cv1", cv[0]);
    e3::setEScalarOnFit(session, "cv5", cv[1]);
    e3::setEScalarOnFit(session, "cv10", cv[2]);
    e3::setEScalarOnFit(session, "N1", first.n);
    e3::setEScalarOnFit(session, "N2", n2);
    e3::setEScalarOnFit(session, "lags", opt.lags);
    e3::setEScalarOnFit(session, "NS", static_cast<double>(series.size()));
    text << "\n\n            Test statistic    1% Critical    5% Critical   10% Critical"
         << "\n Z(t)" << std::fixed << std::setprecision(3) << std::setw(21) << z;
    for (double v : cv) text << std::setw(15) << v;
    text << "\n\nCritical values from MacKinnon (1990, 2010)";
  }
  e3::setEStringOnFit(session, "title", title);
  e3::setEStringOnFit(session, "cmdline", "");
  if (session.eNameContract) {
    auto& names = *session.eNameContract;
    if (names.macros) {
      auto& m = *names.macros;
      m.erase(std::remove(m.begin(), m.end(), "cmdline"), m.end());
    }
    if (!opt.ecm && names.scalars) {
      names.scalars->insert(names.scalars->end(), {"Zt", "cv1", "cv5", "cv10", "N1", "N2", "lags", "NS"});
      names.scalarsReordered = true;  // exact Stata store order has not been measured
    }
  }

  frame.committed = true;
  session.forgetVarPlanes("_egresid");
  session.varMeta["_egresid"].stataType = "double";
  ojson blocks = ojson::array();
  blocks.push_back(replace ? mutationResult(session, "gen", {}, {}, {"_egresid"})
                           : mutationResult(session, "gen", {"_egresid"}));
  blocks.push_back(e3::displayText(text.str()));
  if (opt.regress) {
    blocks.push_back(e3::displayText("Engle-Granger 1st-step regression"));
    blocks.push_back(std::move(first.table));
  }
  if (opt.regress || opt.ecm) {
    blocks.push_back(e3::displayText(title));
    second["noheader"] = true;
    blocks.push_back(std::move(second));
  }
  return blocks;
}
}  // namespace

ojson runEgranger(const eval::ParsedCommand& parsed, SessionState& session) {
  try {
    ojson result = estimate(parsed, session);
    return result.is_array() ? std::move(result) : ojson::array({result});
  } catch (const CobraError& e) {
    return ojson::array({est_detail::engineErrorBlockM4(est_detail::cobraErrorStrM4(e), e.code)});
  } catch (const std::exception& e) {
    return ojson::array({est_detail::engineErrorBlockM4("egranger: " + std::string(e.what()))});
  }
}

}  // namespace piet::handlers
