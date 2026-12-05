#include "numeric.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>

#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

static bool tok(const char* s, double* v = nullptr) {
    double d;
    bool ok = parse_token(s, std::char_traits<char>::length(s), d);
    if (ok && v) *v = d;
    return ok;
}
static bool near(double a, double b) { return std::fabs(a - b) < 1e-12; }

int main() {
    // --- tokens ---
    double v;
    CHECK(tok("-0.5", &v) && v == -0.5);
    CHECK(tok("1.2e-3", &v) && near(v, 1.2e-3));
    CHECK(tok("5.") && tok(".5") && tok("+7") && tok("0") && tok("1E5") && tok("1e+2"));
    CHECK(tok("1e100") && !tok("1.0000001e100") && !tok("-1.1e100"));
    CHECK(!tok("") && !tok(".") && !tok("+") && !tok("e5") && !tok("1e") && !tok("1e+"));
    CHECK(!tok("Infinity") && !tok("NaN") && !tok("inf") && !tok("nan"));
    CHECK(!tok("10x") && !tok("x0") && !tok("abc12") && !tok("0x10") && !tok("1.2.3"));
    CHECK(!tok("1e999"));   // overflow
    CHECK(!tok("1e-999"));  // underflow (ERANGE)

    // --- lines ---
    std::vector<double> x;
    std::string err;
    CHECK(parse_line("", x, err) == ParseStatus::Blank);
    CHECK(parse_line(" \t  ", x, err) == ParseStatus::Blank);
    CHECK(parse_line("1  2\t3  ", x, err) == ParseStatus::Ok && x.size() == 3);
    CHECK(parse_line("1 2 abc", x, err) == ParseStatus::BadToken);
    std::string big;
    for (int i = 0; i < 100000; ++i) big += "1 ";
    CHECK(parse_line(big, x, err) == ParseStatus::Ok && x.size() == 100000);
    big += "1";
    CHECK(parse_line(big, x, err) == ParseStatus::TooManySamples);

    // --- outliers ---
    auto seq = [](int n) {
        std::vector<double> a(n);
        std::iota(a.begin(), a.end(), 0.0);
        return a;
    };
    auto count = [](const std::vector<std::uint8_t>& m) {
        int c = 0;
        for (auto b : m) c += b;
        return c;
    };
    CHECK(count(detect_outliers(seq(1))) == 0);
    CHECK(count(detect_outliers(seq(49))) == 0);
    CHECK(count(detect_outliers(seq(50))) == 0);   // 0..49: no outlier
    auto m100 = detect_outliers(seq(100));
    CHECK(count(m100) == 2 && m100[0] == 1 && m100[99] == 1);
    { auto m51 = detect_outliers(seq(51)); CHECK(count(m51) == 2 && m51[0] == 1 && m51[50] == 1); }
    auto a = seq(100);
    a[10] = 1000;  // original order must be preserved
    auto before = a;
    detect_outliers(a);
    CHECK(a == before);
    std::vector<double> same(100, 3.0);  // ties: equality is healthy
    CHECK(count(detect_outliers(same)) == 0);

    // --- normalization ---
    std::vector<double> c(5, 7.0);
    normalize_minmax(c);
    for (double d : c) CHECK(d == 0.0);
    std::vector<double> n1 = {-5, 0, 5};
    normalize_minmax(n1);
    CHECK(near(n1[0], 0) && near(n1[1], 0.5) && near(n1[2], 1));

    // --- repair ---
    {
        double val[] = {0.10, 0.90, 0.80, 0.40};
        std::uint8_t mk[] = {0, 1, 1, 0};
        auto r = repair_window(val, mk, 4);
        CHECK(near(r[0], 0.10) && near(r[1], 0.25) && near(r[2], 0.25) && near(r[3], 0.40));
    }
    {   // only right neighbour / only left neighbour / no healthy
        double val[] = {9, 9, 0.3, 0.6, 9};
        std::uint8_t mk[] = {1, 1, 0, 0, 1};
        auto r = repair_window(val, mk, 5);
        CHECK(near(r[0], 0.3) && near(r[1], 0.3) && near(r[4], 0.6));
        std::uint8_t all[] = {1, 1, 1, 1, 1};
        auto z = repair_window(val, all, 5);
        for (double d : z) CHECK(d == 0.0);
    }
    {   // big all-outlier window must be fast (linear)
        std::vector<double> bigv(44100, 0.5);
        std::vector<std::uint8_t> bm(44100, 1);
        auto r = repair_window(bigv.data(), bm.data(), bigv.size());
        CHECK(r[0] == 0.0);
    }
    std::puts("numeric: all tests passed");
    return 0;
}