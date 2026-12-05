#include "numeric.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>

namespace {
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_sep(char c) { return c == ' ' || c == '\t' || c == '\r'; }
}  // namespace

bool parse_token(const char* s, std::size_t len, double& out) {
    // Grammar: [+-]?( [0-9]+(\.[0-9]*)? | \.[0-9]+ )( [eE][+-]?[0-9]+ )?
    std::size_t i = 0;
    if (i < len && (s[i] == '+' || s[i] == '-')) ++i;
    std::size_t int_digits = 0, frac_digits = 0;
    while (i < len && is_digit(s[i])) { ++i; ++int_digits; }
    if (i < len && s[i] == '.') {
        ++i;
        while (i < len && is_digit(s[i])) { ++i; ++frac_digits; }
    }
    if (int_digits == 0 && frac_digits == 0) return false;  // also rejects "." and "+"
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < len && (s[i] == '+' || s[i] == '-')) ++i;
        std::size_t exp_digits = 0;
        while (i < len && is_digit(s[i])) { ++i; ++exp_digits; }
        if (exp_digits == 0) return false;
    }
    if (i != len) return false;  // trailing garbage, e.g. "12abc"

    // Grammar is fine; strtod needs a NUL-terminated copy.
    std::string tmp(s, len);
    errno = 0;
    char* end = nullptr;
    double v = std::strtod(tmp.c_str(), &end);
    if (errno != 0) return false;  // overflow / underflow
    if (end != tmp.c_str() + tmp.size()) return false;
    if (!std::isfinite(v) || std::fabs(v) > kMaxAbsValue) return false;
    out = v;
    return true;
}

ParseStatus parse_line(const std::string& line, std::vector<double>& out,
                       std::string& err) {
    out.clear();
    std::size_t i = 0, n = line.size();
    while (i < n) {
        while (i < n && is_sep(line[i])) ++i;
        if (i >= n) break;
        std::size_t j = i;
        while (j < n && !is_sep(line[j])) ++j;
        if (out.size() >= kMaxRowSamples) {
            err = "more than 100000 samples";
            return ParseStatus::TooManySamples;
        }
        double v;
        if (!parse_token(line.data() + i, j - i, v)) {
            err = "invalid numeric token '" + line.substr(i, j - i) + "'";
            return ParseStatus::BadToken;
        }
        out.push_back(v);
        i = j;
    }
    return out.empty() ? ParseStatus::Blank : ParseStatus::Ok;
}

std::vector<std::uint8_t> detect_outliers(const std::vector<double>& x) {
    const std::size_t n = x.size();
    std::vector<std::uint8_t> mask(n, 0);
    if (n < 50) return mask;
    std::vector<double> s(x);  // sorted COPY; x stays untouched
    std::sort(s.begin(), s.end());
    const std::size_t lo = (n - 1) / 50;
    const std::size_t up = (49 * (n - 1) + 49) / 50;
    const double L = s[lo], U = s[up];
    for (std::size_t i = 0; i < n; ++i)
        if (x[i] < L || x[i] > U) mask[i] = 1;  // equality means healthy
    return mask;
}

void normalize_minmax(std::vector<double>& x) {
    if (x.empty()) return;
    auto mm = std::minmax_element(x.begin(), x.end());
    const double a = *mm.first, b = *mm.second;
    if (a == b) {
        std::fill(x.begin(), x.end(), 0.0);
        return;
    }
    const double range = b - a;
    for (double& v : x) {
        double y = (v - a) / range;
        if (y < 0.0) y = 0.0;  // rounding guard (at most ~1e-12 off)
        if (y > 1.0) y = 1.0;
        v = y;
    }
}

std::vector<double> repair_window(const double* v, const std::uint8_t* mask,
                                  std::size_t w) {
    std::vector<double> out(v, v + w);
    // left[i]: nearest healthy index <= i ; right[i]: nearest healthy index >= i
    const std::ptrdiff_t none = -1;
    std::vector<std::ptrdiff_t> left(w, none), right(w, none);
    std::ptrdiff_t last = none;
    for (std::size_t i = 0; i < w; ++i) {
        if (!mask[i]) last = static_cast<std::ptrdiff_t>(i);
        left[i] = last;
    }
    last = none;
    for (std::size_t i = w; i-- > 0;) {
        if (!mask[i]) last = static_cast<std::ptrdiff_t>(i);
        right[i] = last;
    }
    for (std::size_t i = 0; i < w; ++i) {
        if (!mask[i]) continue;
        const bool hl = left[i] != none, hr = right[i] != none;
        if (hl && hr) out[i] = (v[left[i]] + v[right[i]]) / 2.0;
        else if (hl) out[i] = v[left[i]];
        else if (hr) out[i] = v[right[i]];
        else out[i] = 0.0;
    }
    return out;
}