#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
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
}  // namespace

TEST_CASE("simulated counts average to the closed-form expected purchases", "[predictive]") {
    const double x = 2, t_x = 10, T = 39, h = 26;
    const double pa = p_alive(kParams, x, t_x, T);
    const double expected = expected_purchases(kParams, x, t_x, T, h, pa);
    std::mt19937_64 rng(7);
    auto draws = SimulatePredictiveCounts(kParams, x, T, h, pa, 200000, rng);
    REQUIRE(draws.size() == 200000);
    REQUIRE(Mean(draws) == Catch::Approx(expected).epsilon(0.05));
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
        REQUIRE(d == static_cast<double>(static_cast<long>(d)));
    }
}
