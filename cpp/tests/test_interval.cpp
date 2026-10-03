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

namespace {
struct TempFile {
    std::string path;
    explicit TempFile(std::string p) : path(std::move(p)) {}
    ~TempFile() { std::remove(path.c_str()); }
};

double Coverage(const CountIntervals& r, const CustomerFeatures& cohort,
                const std::unordered_map<std::string, double>& x_full) {
    size_t covered = 0;
    for (size_t i = 0; i < cohort.x.size(); ++i) {
        const double y = x_full.at(cohort.customer_id[i]) - cohort.x[i];
        if (y >= r.lower[i] && y <= r.upper[i]) ++covered;
    }
    return static_cast<double>(covered) / static_cast<double>(cohort.x.size());
}
}  // namespace

TEST_CASE("conformal recalibrates a misspecified model; parametric does not", "[interval]") {
    TempFile f("interval_synth_misspec.csv");
    WriteSyntheticCsv(f.path, 2000, 23);
    const CustomerFeatures full = ingest_csv(f.path);
    // Score at as_of - 182d: the backtest then calibrates on (as_of-364d, as_of-182d].
    const CustomerFeatures cohort1 = ingest_csv(f.path, ShiftIsoDate(full.as_of_date, -182));
    std::unordered_map<std::string, double> x_full;
    for (size_t i = 0; i < full.customer_id.size(); ++i) x_full[full.customer_id[i]] = full.x[i];

    struct Run { double cov_conf, cov_para, width_conf, width_para; };
    auto run = [&](double alpha_factor) {
        const ParetoNbdParams bad{kTrue.r, kTrue.alpha * alpha_factor, kTrue.s, kTrue.beta};
        const ParamFitter fitter = [bad](const CustomerFeatures&) { return bad; };
        auto conf = ComputeCountIntervals(IntervalMode::Conformal, f.path, cohort1, bad, fitter, 26.0);
        auto para = ComputeCountIntervals(IntervalMode::Parametric, f.path, cohort1, bad, fitter, 26.0);
        REQUIRE(conf.method == IntervalMethod::Conformal);
        REQUIRE(para.method == IntervalMethod::Parametric);
        Run r{Coverage(conf, cohort1, x_full), Coverage(para, cohort1, x_full), 0.0, 0.0};
        for (size_t i = 0; i < cohort1.x.size(); ++i) {
            r.width_conf += conf.upper[i] - conf.lower[i];
            r.width_para += para.upper[i] - para.lower[i];
        }
        r.width_conf /= static_cast<double>(cohort1.x.size());
        r.width_para /= static_cast<double>(cohort1.x.size());
        return r;
    };

    // Over-predicting model (rates x3): the conformal warp pulls the band in, and keeps coverage.
    const Run over = run(1.0 / 3.0);
    INFO("over: conf cov " << over.cov_conf << " para cov " << over.cov_para << " widths "
                          << over.width_conf << " / " << over.width_para);
    REQUIRE(over.cov_conf >= 0.85);
    REQUIRE(over.width_conf < 0.95 * over.width_para);

    // Under-predicting model (rates / 10): parametric bands are too narrow and under-cover;
    // conformal widens them and covers more.
    const Run under = run(10.0);
    INFO("under: conf cov " << under.cov_conf << " para cov " << under.cov_para << " widths "
                           << under.width_conf << " / " << under.width_para);
    REQUIRE(under.cov_conf >= 0.85);
    REQUIRE(under.cov_conf > under.cov_para + 0.02);
    REQUIRE(under.width_conf > 1.5 * under.width_para);
}

TEST_CASE("too few calibration customers falls back to parametric with a note", "[interval]") {
    TempFile f("interval_few_cal.csv");
    WriteSyntheticCsv(f.path, 50, 3);
    const CustomerFeatures full = ingest_csv(f.path);
    auto r = ComputeCountIntervals(IntervalMode::Conformal, f.path, full, kTrue, TrueFitter(), 26.0);
    REQUIRE(r.method == IntervalMethod::Parametric);
    REQUIRE(r.note.find("too few customers") != std::string::npos);
}
