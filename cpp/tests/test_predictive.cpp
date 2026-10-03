#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/predictive.hpp"

using namespace pareto_nbd;

namespace {
const ParetoNbdParams kParams{0.55, 10.58, 0.61, 11.67};
double Mean(const std::vector<double>& v) {
    return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
}
// The q-quantile of v (nearest rank on a sorted copy).
double Quantile(std::vector<double> v, double q) {
    std::sort(v.begin(), v.end());
    const auto idx = static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5);
    return v[std::min(idx, v.size() - 1)];
}
bool AllZero(const std::vector<double>& v) {
    return std::all_of(v.begin(), v.end(), [](double d) { return d == 0.0; });
}
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();
}  // namespace

TEST_CASE("simulated counts average to the closed-form expected purchases", "[predictive]") {
    const double x = 2, t_x = 10, T = 39, h = 26;
    const double pa = p_alive(kParams, x, t_x, T);
    const double expected = expected_purchases(kParams, x, t_x, T, h, pa);
    std::mt19937_64 rng(7);
    auto draws = SimulatePredictiveCounts(kParams, x, T, h, pa, 200000, rng);
    REQUIRE(draws.size() == 200000);
    REQUIRE(Mean(draws) == Catch::Approx(expected).epsilon(0.02));
}

TEST_CASE("simulated counts have the spread of a larger reference simulation", "[predictive]") {
    const double x = 2, t_x = 10, T = 39, h = 26;
    const double pa = p_alive(kParams, x, t_x, T);
    std::mt19937_64 ref_rng(20261003);
    const auto ref = SimulatePredictiveCounts(kParams, x, T, h, pa, 1000000, ref_rng);
    std::mt19937_64 rng(7);
    const auto draws = SimulatePredictiveCounts(kParams, x, T, h, pa, 200000, rng);
    // The sample's 95th percentile must sit between the reference's 93rd and 97th percentiles:
    // +-0.02 in CDF terms, ~40 standard errors of the sample's empirical CDF at the 95th
    // percentile (sqrt(0.95 * 0.05 / 200000) ~ 0.00049). The reference comes from the same
    // simulator with another seed, so this guards sampling stability (no seed-dependent
    // collapse or blow-up of the spread), not the correctness of the distribution's shape.
    const double q95 = Quantile(draws, 0.95);
    INFO("q95 " << q95 << " ref band [" << Quantile(ref, 0.93) << ", " << Quantile(ref, 0.97)
                << "]");
    REQUIRE(q95 >= Quantile(ref, 0.93));
    REQUIRE(q95 <= Quantile(ref, 0.97));
    REQUIRE(q95 > 0.0);  // the band is not degenerate at zero for this customer
}

TEST_CASE("a customer with P(alive)=0 never purchases", "[predictive]") {
    std::mt19937_64 rng(1);
    auto draws = SimulatePredictiveCounts(kParams, 3, 39, 26, 0.0, 1000, rng);
    for (double d : draws) REQUIRE(d == 0.0);
}

TEST_CASE("draws are non-negative integers and reproducible for a seed", "[predictive]") {
    std::mt19937_64 a(42), b(42);
    auto da = SimulatePredictiveCounts(kParams, 5, 39, 26, 0.9, 500, a);
    auto db = SimulatePredictiveCounts(kParams, 5, 39, 26, 0.9, 500, b);
    REQUIRE(da == db);
    for (double d : da) {
        REQUIRE(d >= 0.0);
        REQUIRE(d == static_cast<double>(static_cast<int64_t>(d)));
    }
}

TEST_CASE("invalid simulator inputs yield all-zero draws instead of undefined behaviour",
          "[predictive][guards]") {
    std::mt19937_64 rng(3);
    const size_t n = 200;
    SECTION("non-finite x") {
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, kNaN, 39, 26, 0.9, n, rng)));
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, kInf, 39, 26, 0.9, n, rng)));
    }
    SECTION("non-finite T") {
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, kNaN, 26, 0.9, n, rng)));
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, kInf, 26, 0.9, n, rng)));
    }
    SECTION("non-finite horizon") {
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, 39, kNaN, 0.9, n, rng)));
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, 39, kInf, 0.9, n, rng)));
    }
    SECTION("non-finite P(alive)") {
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, 39, 26, kNaN, n, rng)));
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, 39, 26, kInf, n, rng)));
    }
    SECTION("alpha + T not positive") {
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, 2, -kParams.alpha, 26, 0.9, n, rng)));
    }
    SECTION("beta + T not positive (alpha + T still positive)") {
        const ParetoNbdParams p{0.55, 20.0, 0.61, 5.0};
        REQUIRE(AllZero(SimulatePredictiveCounts(p, 2, -6.0, 26, 0.9, n, rng)));
    }
    SECTION("s not positive") {
        const ParetoNbdParams p{0.55, 10.58, 0.0, 11.67};
        REQUIRE(AllZero(SimulatePredictiveCounts(p, 2, 39, 26, 0.9, n, rng)));
        const ParetoNbdParams q{0.55, 10.58, -1.0, 11.67};
        REQUIRE(AllZero(SimulatePredictiveCounts(q, 2, 39, 26, 0.9, n, rng)));
    }
    SECTION("r + x not positive") {
        REQUIRE(AllZero(SimulatePredictiveCounts(kParams, -kParams.r, 39, 26, 0.9, n, rng)));
    }
}

TEST_CASE("a huge but finite Poisson mean draws a non-negative count", "[predictive][guards]") {
    // lambda ~ Gamma(r + x, alpha + T) with an enormous r: means far above 2^31 used to
    // overflow a 32-bit long draw on Windows.
    const ParetoNbdParams p{1e12, 1.0, 0.61, 11.67};
    std::mt19937_64 rng(9);
    const auto d = SimulatePredictiveCounts(p, 0, 1, 26, 1.0, 20, rng);
    for (double v : d) REQUIRE(v > 1e9);
}
