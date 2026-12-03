// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// reshape long's numeric j, read from the wide variables' names.
//
// Stata's reshape takes the text that stands where the stub's `@` is in each
// matching name, reads it with real(), and then looks every stub's column up
// again under the name that number spells: `x01 x02` give j = 1 2 and the
// columns sought are x1 and x2 (not found, so x is missing and x01/x02 are
// carried as constants); `y1e1` gives j = 10 and y10 is sought; a text real()
// does not read (`x`, `1a`, `0x1A`, `_1`) gives no j value. The engine's
// reshape and PIET's reshape handler both need this rule, so it lives here.
#pragma once
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <regex>
#include <string>

namespace cecon {

// real(text): the number Stata's real() reads, or nullopt where it answers
// missing. Blanks around the text are ignored; a decimal number, a `d`/`D`
// exponent (1d3 is 1000) and the %21x hexadecimal form (1.0X+3 is 8) are read;
// an underscore, inf, nan, a C hex literal or a magnitude at or above Stata's
// largest double make it missing.
inline std::optional<double> reshape_suffix_real(const std::string& raw) {
    size_t a = 0, b = raw.size();
    while (a < b && raw[a] == ' ') ++a;
    while (b > a && raw[b - 1] == ' ') --b;
    const std::string t = raw.substr(a, b - a);
    if (t.empty() || t.find('_') != std::string::npos) return std::nullopt;
    static const std::regex reDec(R"(^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eEdD][+-]?\d+)?$)");
    static const std::regex reHex(R"(^([+-]?)([01])\.([0-9a-fA-F]{1,13})[xX]([+-])([0-9a-fA-F]{1,3})$)");
    double v = 0;
    std::smatch m;
    if (std::regex_match(t, reDec)) {
        std::string s = t;
        for (char& c : s)
            if (c == 'd' || c == 'D') c = 'e';
        v = std::strtod(s.c_str(), nullptr);
    } else if (std::regex_match(t, m, reHex)) {
        const long power = std::strtol(m.str(5).c_str(), nullptr, 16) * (m.str(4) == "-" ? -1 : 1);
        if (power < -0x3ff || power > 0x3ff) return std::nullopt;
        const std::string frac = m.str(3);
        if (m.str(2) == "0") {
            if (frac.find_first_not_of('0') != std::string::npos || power != -0x3ff) return std::nullopt;
            return 0.0;
        }
        double mant = 1.0, scale = 1.0;
        for (char c : frac) {
            scale /= 16.0;
            mant += scale * static_cast<double>(std::strtol(std::string(1, c).c_str(), nullptr, 16));
        }
        v = (m.str(1) == "-" ? -1.0 : 1.0) * std::ldexp(mant, static_cast<int>(power));
    } else {
        return std::nullopt;
    }
    if (!std::isfinite(v) || std::fabs(v) >= 8.98846567431158e307) return std::nullopt;
    return v;
}

// The text a j value spells in a variable name: the text a macro holds for the
// number (`local el = #`), whole numbers of at most 16 digits as digits; any
// other value takes an e-notation or decimal-point form, which no variable name
// can hold, so a column sought under it is never found.
inline std::string reshape_value_text(double v) {
    if (v == 0.0) return "0";
    if (v == std::floor(v) && std::fabs(v) < 1e16) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.0f", v);
        return buf;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.11e", v);
    return buf;
}

}  // namespace cecon
