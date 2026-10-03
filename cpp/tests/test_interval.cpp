#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <random>
#include <unordered_map>
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/interval.hpp"

using namespace pareto_nbd;

namespace {

const ParetoNbdParams kTrue{0.8, 10.0, 0.6, 12.0};

// Writes a transaction log drawn from the Pareto/NBD model with kTrue: customers are acquired
// uniformly over the first 200 days of a 700-day window, buy at rate lambda per week while
// alive, and die after an Exp(mu) number of weeks.
void WriteSyntheticCsv(const std::string& path, size_t n, uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::gamma_distribution<double> lam_d(kTrue.r, 1.0 / kTrue.alpha);
    std::gamma_distribution<double> mu_d(kTrue.s, 1.0 / kTrue.beta);
    std::uniform_real_distribution<double> acq_d(0.0, 200.0);
    std::ofstream out(path);
    out << "customer_id,transaction_date,amount\n";
    for (size_t i = 0; i < n; ++i) {
        const double lam = lam_d(rng), mu = mu_d(rng);
        const int acq = static_cast<int>(acq_d(rng));
        const double life_days = std::exponential_distribution<double>(mu)(rng) * 7.0;
        const std::string id = "C" + std::to_string(100000 + i);
        out << id << "," << ShiftIsoDate("2023-01-02", acq) << ",10.0\n";
        const double rate_per_day = lam / 7.0;
        double t = 0.0;
        while (true) {
            t += std::exponential_distribution<double>(rate_per_day)(rng);
            if (t > life_days || acq + t >= 700.0) break;
            out << id << "," << ShiftIsoDate("2023-01-02", acq + static_cast<int>(t)) << ",10.0\n";
        }
    }
    // Guarantee data on the last day so every run shares the same as-of date.
    out << "C100000," << ShiftIsoDate("2023-01-02", 699) << ",10.0\n";
}

ParamFitter TrueFitter() {
    return [](const CustomerFeatures&) { return kTrue; };
}

}  // namespace

TEST_CASE("ParseIntervalMode round-trips the four modes and rejects others", "[interval]") {
    for (const char* s : {"auto", "conformal", "parametric", "none"}) {
        auto m = ParseIntervalMode(s);
        REQUIRE(m.has_value());
        REQUIRE(ToString(*m) == s);
    }
    REQUIRE_FALSE(ParseIntervalMode("bogus").has_value());
    REQUIRE(ToString(IntervalMethod::None).empty());
    REQUIRE(ToString(IntervalMethod::Conformal) == "conformal");
}

TEST_CASE("mode none returns no intervals", "[interval]") {
    CustomerFeatures c;
    c.customer_id = {"A"}; c.x = {1}; c.t_x = {2}; c.T_cal = {5};
    auto r = ComputeCountIntervals(IntervalMode::None, "unused.csv", c, kTrue, TrueFitter(), 26.0);
    REQUIRE(r.method == IntervalMethod::None);
    REQUIRE(r.lower.empty());
    REQUIRE(r.upper.empty());
}

TEST_CASE("parametric 90% interval covers realized counts under the true parameters", "[interval]") {
    const std::string path = "interval_synth_cov.csv";
    WriteSyntheticCsv(path, 2000, 11);
    const CustomerFeatures full = ingest_csv(path);
    const CustomerFeatures cal = ingest_csv(path, ShiftIsoDate(full.as_of_date, -182));
    std::unordered_map<std::string, double> x_full;
    for (size_t i = 0; i < full.customer_id.size(); ++i) x_full[full.customer_id[i]] = full.x[i];

    auto r = ComputeCountIntervals(IntervalMode::Parametric, path, cal, kTrue, TrueFitter(), 26.0);
    REQUIRE(r.method == IntervalMethod::Parametric);
    REQUIRE(r.lower.size() == cal.x.size());
    REQUIRE(r.upper.size() == cal.x.size());
    size_t covered = 0;
    for (size_t i = 0; i < cal.x.size(); ++i) {
        REQUIRE(r.lower[i] >= 0.0);
        REQUIRE(r.lower[i] <= r.upper[i]);
        const double y = x_full[cal.customer_id[i]] - cal.x[i];
        if (y >= r.lower[i] && y <= r.upper[i]) ++covered;
    }
    REQUIRE(static_cast<double>(covered) / static_cast<double>(cal.x.size()) >= 0.85);
    std::remove(path.c_str());
}

TEST_CASE("conformal mode backtests on the upload and reports the conformal method", "[interval]") {
    const std::string path = "interval_synth_conf.csv";
    WriteSyntheticCsv(path, 1500, 5);
    const CustomerFeatures full = ingest_csv(path);
    auto r = ComputeCountIntervals(IntervalMode::Conformal, path, full, kTrue, TrueFitter(), 26.0);
    REQUIRE(r.method == IntervalMethod::Conformal);
    REQUIRE(r.note.empty());
    REQUIRE(r.lower.size() == full.x.size());
    for (size_t i = 0; i < full.x.size(); ++i) REQUIRE(r.lower[i] <= r.upper[i]);
    std::remove(path.c_str());
}

TEST_CASE("short history falls back from conformal to parametric with a note", "[interval]") {
    const std::string path = "interval_short.csv";
    {
        std::ofstream out(path);
        out << "customer_id,transaction_date,amount\n"
               "A,2024-01-01,10.0\nA,2024-01-08,5.0\nB,2024-01-01,3.0\nC,2024-01-15,20.0\n";
    }
    const CustomerFeatures c = ingest_csv(path);
    for (IntervalMode m : {IntervalMode::Auto, IntervalMode::Conformal}) {
        auto r = ComputeCountIntervals(m, path, c, kTrue, TrueFitter(), 26.0);
        REQUIRE(r.method == IntervalMethod::Parametric);
        REQUIRE(r.note.rfind("Calibrated range unavailable", 0) == 0);
        REQUIRE(r.lower.size() == c.x.size());
    }
    std::remove(path.c_str());
}

TEST_CASE("an oversized cohort gets no interval and an explanatory note", "[interval]") {
    CustomerFeatures c;
    const size_t n = kIntervalMaxCustomers + 1;
    c.customer_id.assign(n, "A"); c.x.assign(n, 0); c.t_x.assign(n, 0); c.T_cal.assign(n, 5);
    auto r = ComputeCountIntervals(IntervalMode::Parametric, "unused.csv", c, kTrue, TrueFitter(), 26.0);
    REQUIRE(r.method == IntervalMethod::None);
    REQUIRE_FALSE(r.note.empty());
}
