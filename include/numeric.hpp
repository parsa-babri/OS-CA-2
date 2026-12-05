#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

constexpr std::size_t kMaxRowSamples = 100000;
constexpr double kMaxAbsValue = 1e100;

// Validates one token against the grammar of the assignment, then converts it.
// Returns false on any grammar error, ERANGE, non-finite value or |x| > 1e100.
bool parse_token(const char* s, std::size_t len, double& out);

enum class ParseStatus { Ok, Blank, BadToken, TooManySamples };

// Blank/whitespace-only line -> Blank (out is empty).
// On error, 'err' holds a short description (without the line number).
ParseStatus parse_line(const std::string& line, std::vector<double>& out,
                       std::string& err);

// Mask: 0 = healthy, 1 = outlier. Input is never modified or reordered.
std::vector<std::uint8_t> detect_outliers(const std::vector<double>& x);

// Min-Max over ALL samples (outliers and incomplete tail included), in place.
void normalize_minmax(std::vector<double>& x);

// Repairs one window of w samples using only that window.
// Reads the ORIGINAL values/mask, returns a new array.
std::vector<double> repair_window(const double* v, const std::uint8_t* mask,
                                  std::size_t w);