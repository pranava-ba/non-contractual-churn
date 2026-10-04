#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <ios>
#include <limits>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/interval.hpp"

using namespace pareto_nbd;

namespace {

// Removes a temp file on scope exit, even when a REQUIRE fails.
struct TempFile {
    std::string path;
    explicit TempFile(std::string p) : path(std::move(p)) {}
    ~TempFile() { std::remove(path.c_str()); }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
};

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
    const TempFile f("interval_synth_cov.csv");
    const std::string& path = f.path;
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
}

TEST_CASE("conformal mode backtests on the upload and reports the conformal method", "[interval]") {
    const TempFile f("interval_synth_conf.csv");
    const std::string& path = f.path;
    WriteSyntheticCsv(path, 1500, 5);
    const CustomerFeatures full = ingest_csv(path);
    auto r = ComputeCountIntervals(IntervalMode::Conformal, path, full, kTrue, TrueFitter(), 26.0);
    REQUIRE(r.method == IntervalMethod::Conformal);
    REQUIRE(r.note.empty());
    REQUIRE(r.lower.size() == full.x.size());
    for (size_t i = 0; i < full.x.size(); ++i) REQUIRE(r.lower[i] <= r.upper[i]);
}

TEST_CASE("short history falls back from conformal to parametric with a note", "[interval]") {
    const TempFile f("interval_short.csv");
    const std::string& path = f.path;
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

TEST_CASE("too few SCORABLE calibration customers falls back to parametric with a note",
          "[interval]") {
    // 300 customers all have history before the backtest cutoff (cal.x.size() >= 100), but the
    // cohort being scored holds only 40 of them, so at most 40 calibration PITs exist: the
    // pits.size() < kMinCalibrationCustomers branch, not the cal.x.size() one.
    TempFile f("interval_few_pits.csv");
    WriteSyntheticCsv(f.path, 300, 17);
    const CustomerFeatures full = ingest_csv(f.path);
    const CustomerFeatures cal = ingest_csv(f.path, ShiftIsoDate(full.as_of_date, -182));
    REQUIRE(cal.x.size() >= kMinCalibrationCustomers);
    CustomerFeatures subset;
    subset.has_monetary = full.has_monetary;
    subset.as_of_date = full.as_of_date;
    for (size_t i = 0; i < 40; ++i) {
        subset.customer_id.push_back(full.customer_id[i]);
        subset.x.push_back(full.x[i]);
        subset.t_x.push_back(full.t_x[i]);
        subset.T_cal.push_back(full.T_cal[i]);
        subset.m_bar.push_back(full.m_bar[i]);
    }
    auto r = ComputeCountIntervals(IntervalMode::Conformal, f.path, subset, kTrue, TrueFitter(), 26.0);
    INFO(r.note);
    REQUIRE(r.method == IntervalMethod::Parametric);
    REQUIRE(r.note.find("too few scorable customers (") != std::string::npos);
    REQUIRE(r.note.find("too few customers (") == std::string::npos);
    REQUIRE(r.lower.size() == subset.x.size());
}

TEST_CASE("a malformed or empty cohort as-of date falls back with an accurate note", "[interval]") {
    TempFile f("interval_bad_as_of.csv");
    WriteSyntheticCsv(f.path, 300, 19);
    CustomerFeatures cohort = ingest_csv(f.path);
    for (const char* bad : {"", "not-a-date", "2024-02-30"}) {
        INFO("as_of_date '" << bad << "'");
        cohort.as_of_date = bad;
        auto r = ComputeCountIntervals(IntervalMode::Auto, f.path, cohort, kTrue, TrueFitter(), 26.0);
        INFO(r.note);
        REQUIRE(r.method == IntervalMethod::Parametric);
        REQUIRE(r.note.rfind("Calibrated range unavailable", 0) == 0);
        REQUIRE(r.note.find("as-of date") != std::string::npos);
        // Not blamed on the upload's length: the history is long enough, the date is the problem.
        REQUIRE(r.note.find("weeks of history") == std::string::npos);
        REQUIRE(r.lower.size() == cohort.x.size());
    }
}

TEST_CASE("AliveProbabilities is P(alive) per customer, NaN where the forecast is unavailable",
          "[interval][alive]") {
    CustomerFeatures c;
    c.customer_id = {"a", "b", "c"};
    c.x = {0.0, 5.0, 2.0};
    c.t_x = {0.0, 25.0, 29.0};
    c.T_cal = {30.0, 30.0, 30.0};
    const auto ok = AliveProbabilities(kTrue, c);
    REQUIRE(ok.size() == 3);
    for (size_t i = 0; i < 3; ++i) REQUIRE(ok[i] == p_alive(kTrue, c.x[i], c.t_x[i], c.T_cal[i]));
    // The x == 0 customer overflows under these parameters (worker test premise).
    const ParetoNbdParams overflow{0.7, 1e-6, 0.6, 100.0};
    const auto o = AliveProbabilities(overflow, c);
    REQUIRE(std::isnan(o[0]));
    REQUIRE(std::isfinite(o[1]));
}

TEST_CASE("intervals are identical with and without precomputed P(alive)", "[interval][alive]") {
    TempFile f("interval_precomputed_alive.csv");
    WriteSyntheticCsv(f.path, 600, 29);
    const CustomerFeatures cohort = ingest_csv(f.path);
    const std::vector<double> alive = AliveProbabilities(kTrue, cohort);
    for (IntervalMode m : {IntervalMode::Conformal, IntervalMode::Parametric}) {
        INFO("mode " << ToString(m));
        auto own = ComputeCountIntervals(m, f.path, cohort, kTrue, TrueFitter(), 26.0, 777);
        auto pre = ComputeCountIntervals(m, f.path, cohort, kTrue, TrueFitter(), 26.0, 777, &alive);
        REQUIRE(own.method == pre.method);
        REQUIRE(own.note == pre.note);
        REQUIRE(own.lower == pre.lower);
        REQUIRE(own.upper == pre.upper);
    }
    // A vector of the wrong length is ignored rather than read out of bounds.
    const std::vector<double> short_alive(3, 0.5);
    auto own = ComputeCountIntervals(IntervalMode::Parametric, f.path, cohort, kTrue, TrueFitter(),
                                     26.0, 777);
    auto bad = ComputeCountIntervals(IntervalMode::Parametric, f.path, cohort, kTrue, TrueFitter(),
                                     26.0, 777, &short_alive);
    REQUIRE(own.lower == bad.lower);
    REQUIRE(own.upper == bad.upper);
}

TEST_CASE("ComputeCountIntervals uses the precomputed P(alive) it is given", "[interval][alive]") {
    TempFile f("interval_precomputed_used.csv");
    WriteSyntheticCsv(f.path, 200, 31);
    const CustomerFeatures cohort = ingest_csv(f.path);
    // Everyone certainly dead: no customer can buy again, so every band collapses to [0, 0].
    const std::vector<double> dead(cohort.x.size(), 0.0);
    auto r = ComputeCountIntervals(IntervalMode::Parametric, f.path, cohort, kTrue, TrueFitter(),
                                   26.0, 777, &dead);
    REQUIRE(r.method == IntervalMethod::Parametric);
    for (size_t i = 0; i < cohort.x.size(); ++i) REQUIRE(r.upper[i] == 0.0);
    auto own = ComputeCountIntervals(IntervalMode::Parametric, f.path, cohort, kTrue, TrueFitter(),
                                     26.0, 777);
    REQUIRE(std::any_of(own.upper.begin(), own.upper.end(), [](double u) { return u > 0.0; }));
}

// ---- PIT calibration diagnostic: SummarizePits and CountIntervals::pit ----

namespace {
// Brute-force one-sample KS statistic against Uniform(0,1): max_i max(i/n - u_(i), u_(i) - (i-1)/n).
double BruteForceKs(std::vector<double> u) {
    std::sort(u.begin(), u.end());
    const double n = static_cast<double>(u.size());
    double d = 0.0;
    for (size_t i = 1; i <= u.size(); ++i) {
        d = (std::max)(d, static_cast<double>(i) / n - u[i - 1]);
        d = (std::max)(d, u[i - 1] - static_cast<double>(i - 1) / n);
    }
    return d;
}
int64_t Sum(const std::vector<int64_t>& v) {
    int64_t s = 0;
    for (int64_t x : v) s += x;
    return s;
}
}  // namespace

TEST_CASE("SummarizePits bins PITs into 10 equal bins with 1.0 in the last bin", "[interval][pit]") {
    // Bin k is [k/10, (k+1)/10), except the last, which is [0.9, 1.0].
    const std::vector<double> u{0.0, 0.05, 0.1, 0.1, 0.15, 0.2, 0.35, 0.5, 0.55, 0.999, 1.0, 0.9};
    const PitSummary s = SummarizePits(u);
    REQUIRE(kPitBins == 10);
    REQUIRE(kMinPitSamples == static_cast<int64_t>(kMinCalibrationCustomers));
    REQUIRE(s.bins == std::vector<int64_t>{2, 3, 1, 1, 0, 2, 0, 0, 0, 3});
    REQUIRE(s.n == static_cast<int64_t>(u.size()));
    REQUIRE(Sum(s.bins) == s.n);
    REQUIRE(s.ks == BruteForceKs(u));
    REQUIRE(s.ks_critical_5pct == 1.36 / std::sqrt(static_cast<double>(u.size())));
}

TEST_CASE("SummarizePits puts values within an ulp of a bin edge in the right bin",
          "[interval][pit]") {
    struct Case { double u; int bin; };
    const std::vector<Case> cases{
        {std::nextafter(0.1, 0.0), 0}, {0.1, 1},
        {std::nextafter(0.3, 0.0), 2}, {0.3, 3}, {0.1 * 3, 3},  // 0.30000000000000004
        {std::nextafter(0.7, 0.0), 6}, {0.7, 7}, {std::nextafter(0.7, 1.0), 7},
        {std::nextafter(0.9, 0.0), 8}, {0.9, 9}, {std::nextafter(0.9, 1.0), 9},
        {std::nextafter(1.0, 0.0), 9}, {1.0, 9}, {0.0, 0}, {std::nextafter(0.0, 1.0), 0},
    };
    // The cases must really exercise the edge correction: for some of them the naive
    // floor(u * 10) lands in the wrong bin (u * 10 rounds across the edge).
    int naive_wrong = 0;
    for (const Case& c : cases) {
        INFO("u = " << std::hexfloat << c.u << std::defaultfloat << " expected bin " << c.bin);
        // The expected bin agrees with the [k/10, (k+1)/10) definition on these doubles.
        REQUIRE(c.u >= static_cast<double>(c.bin) / 10.0);
        if (c.bin < 9) REQUIRE(c.u < static_cast<double>(c.bin + 1) / 10.0);
        const PitSummary s = SummarizePits({c.u});
        std::vector<int64_t> want(10, 0);
        want[static_cast<size_t>(c.bin)] = 1;
        REQUIRE(s.bins == want);
        const int naive = (std::min)(static_cast<int>(std::floor(c.u * 10.0)), 9);
        if (naive != c.bin) ++naive_wrong;
    }
    REQUIRE(naive_wrong > 0);
}

TEST_CASE("SummarizePits KS matches a hand-computed value", "[interval][pit]") {
    // Sorted {0.2, 0.9}, n = 2: i=1 -> max(0.5-0.2, 0.2-0) = 0.3, i=2 -> max(1-0.9, 0.9-0.5) = 0.4.
    const PitSummary s = SummarizePits({0.9, 0.2});
    REQUIRE(std::fabs(s.ks - 0.4) < 1e-15);
    // A single PIT u: KS = max(1 - u, u).
    REQUIRE(std::fabs(SummarizePits({0.25}).ks - 0.75) < 1e-15);
}

TEST_CASE("ClipPitsToUnitInterval clips rounding drift so the summary is never dropped",
          "[interval][pit]") {
    const double over = std::nextafter(1.0, 2.0);  // 1.0000000000000002
    std::vector<double> u{over, -1e-17, 0.5, 0.0, 1.0};
    REQUIRE_THROWS_AS(SummarizePits(u), std::invalid_argument);  // unclipped: rejected
    ClipPitsToUnitInterval(u);
    REQUIRE(u == std::vector<double>{1.0, 0.0, 0.5, 0.0, 1.0});
    const PitSummary s = SummarizePits(u);
    REQUIRE(s.n == 5);
    REQUIRE(s.bins[0] == 2);
    REQUIRE(s.bins[5] == 1);
    REQUIRE(s.bins[9] == 2);
    // NaN is not "clipped" into range: it stays NaN and is still rejected.
    std::vector<double> nan{std::nan("")};
    ClipPitsToUnitInterval(nan);
    REQUIRE(std::isnan(nan[0]));
}

TEST_CASE("SummarizePits KS matches a brute-force computation on random PITs", "[interval][pit]") {
    std::mt19937_64 rng(4242);
    std::uniform_real_distribution<double> unif(0.0, 1.0);
    std::vector<double> u(537);
    for (double& x : u) x = unif(rng) * unif(rng);  // deliberately non-uniform
    const PitSummary s = SummarizePits(u);
    REQUIRE(s.n == 537);
    REQUIRE(Sum(s.bins) == 537);
    REQUIRE(std::fabs(s.ks - BruteForceKs(u)) < 1e-15);
}

TEST_CASE("SummarizePits: a uniform grid passes the 5% KS check, a point mass does not",
          "[interval][pit]") {
    std::vector<double> grid(1000);
    for (size_t i = 0; i < grid.size(); ++i) grid[i] = (static_cast<double>(i) + 0.5) / 1000.0;
    const PitSummary g = SummarizePits(grid);
    REQUIRE(g.ks < 1e-3);
    REQUIRE(g.ks <= g.ks_critical_5pct);
    for (int64_t b : g.bins) REQUIRE(b == 100);

    const PitSummary p = SummarizePits(std::vector<double>(200, 0.5));
    REQUIRE(p.n == 200);
    REQUIRE(p.bins[5] == 200);
    REQUIRE(p.ks >= 0.5);
    REQUIRE(p.ks > p.ks_critical_5pct);
}

TEST_CASE("SummarizePits rejects empty, NaN and out-of-range input", "[interval][pit]") {
    REQUIRE_THROWS_AS(SummarizePits({}), std::invalid_argument);
    REQUIRE_THROWS_AS(SummarizePits({0.2, std::nan(""), 0.4}), std::invalid_argument);
    REQUIRE_THROWS_AS(SummarizePits({0.2, 1.0000001}), std::invalid_argument);
    REQUIRE_THROWS_AS(SummarizePits({-1e-9, 0.5}), std::invalid_argument);
    REQUIRE_THROWS_AS(SummarizePits({std::numeric_limits<double>::infinity()}),
                      std::invalid_argument);
}

TEST_CASE("conformal mode returns the backtest's PIT summary; intervals are unchanged",
          "[interval][pit]") {
    TempFile f("interval_pit_conf.csv");
    WriteSyntheticCsv(f.path, 1500, 5);
    const CustomerFeatures full = ingest_csv(f.path);
    for (IntervalMode m : {IntervalMode::Conformal, IntervalMode::Auto}) {
        INFO("mode " << ToString(m));
        auto a = ComputeCountIntervals(m, f.path, full, kTrue, TrueFitter(), 26.0, 99);
        auto b = ComputeCountIntervals(m, f.path, full, kTrue, TrueFitter(), 26.0, 99);
        REQUIRE(a.method == IntervalMethod::Conformal);
        REQUIRE(a.pit.has_value());
        REQUIRE(a.pit->bins.size() == static_cast<size_t>(kPitBins));
        REQUIRE(a.pit->n >= kMinPitSamples);
        REQUIRE(Sum(a.pit->bins) == a.pit->n);
        // Every scorable calibration customer that is in the cohort contributes one PIT: with
        // the true parameters nothing overflows, so n is the calibration cohort's size.
        const CustomerFeatures cal = ingest_csv(f.path, ShiftIsoDate(full.as_of_date, -182));
        REQUIRE(a.pit->n == static_cast<int64_t>(cal.x.size()));
        REQUIRE(a.pit->ks_critical_5pct == 1.36 / std::sqrt(static_cast<double>(a.pit->n)));
        // The true model is calibrated: the raw PITs pass the 5% check.
        INFO("ks " << a.pit->ks << " crit " << a.pit->ks_critical_5pct);
        REQUIRE(a.pit->ks <= a.pit->ks_critical_5pct);
        // Deterministic, and the summary does not perturb the intervals.
        REQUIRE(a.pit->bins == b.pit->bins);
        REQUIRE(a.pit->ks == b.pit->ks);
        REQUIRE(a.lower == b.lower);
        REQUIRE(a.upper == b.upper);
    }
}

TEST_CASE("the PIT summary is null whenever the backtest did not produce PITs", "[interval][pit]") {
    TempFile f("interval_pit_null.csv");
    WriteSyntheticCsv(f.path, 600, 37);
    const CustomerFeatures full = ingest_csv(f.path);
    auto para = ComputeCountIntervals(IntervalMode::Parametric, f.path, full, kTrue, TrueFitter(), 26.0);
    REQUIRE(para.method == IntervalMethod::Parametric);
    REQUIRE_FALSE(para.pit.has_value());
    auto none = ComputeCountIntervals(IntervalMode::None, f.path, full, kTrue, TrueFitter(), 26.0);
    REQUIRE_FALSE(none.pit.has_value());

    // Fallback to parametric (too few calibration customers).
    TempFile few("interval_pit_few.csv");
    WriteSyntheticCsv(few.path, 50, 3);
    const CustomerFeatures small = ingest_csv(few.path);
    auto fb = ComputeCountIntervals(IntervalMode::Conformal, few.path, small, kTrue, TrueFitter(), 26.0);
    REQUIRE(fb.method == IntervalMethod::Parametric);
    REQUIRE_FALSE(fb.pit.has_value());

    // Fallback because the backtest's fit throws.
    const ParamFitter boom = [](const CustomerFeatures&) -> ParetoNbdParams {
        throw std::runtime_error("fit exploded");
    };
    auto thrown = ComputeCountIntervals(IntervalMode::Auto, f.path, full, kTrue, boom, 26.0);
    REQUIRE(thrown.method == IntervalMethod::Parametric);
    REQUIRE_FALSE(thrown.pit.has_value());
}

TEST_CASE("conformal intervals are identical with the PIT summary disabled; a misspecified "
          "model fails the KS check",
          "[interval][pit]") {
    // The summary is computed after the band is built, from the same PITs, and must never feed
    // back into the warp: the band with SummarizePits switched off (test seam) is identical.
    TempFile f("interval_pit_misspec.csv");
    WriteSyntheticCsv(f.path, 2000, 23);
    const CustomerFeatures full = ingest_csv(f.path);
    const CustomerFeatures cohort1 = ingest_csv(f.path, ShiftIsoDate(full.as_of_date, -182));
    const ParetoNbdParams bad{kTrue.r, kTrue.alpha * 10.0, kTrue.s, kTrue.beta};
    const ParamFitter fitter = [bad](const CustomerFeatures&) { return bad; };
    struct EnableOnExit {
        ~EnableOnExit() { SetPitSummaryEnabledForTest(true); }
    } restore;
    SetPitSummaryEnabledForTest(false);
    auto without = ComputeCountIntervals(IntervalMode::Conformal, f.path, cohort1, bad, fitter, 26.0);
    SetPitSummaryEnabledForTest(true);
    auto a = ComputeCountIntervals(IntervalMode::Conformal, f.path, cohort1, bad, fitter, 26.0);
    REQUIRE(without.method == IntervalMethod::Conformal);
    REQUIRE_FALSE(without.pit.has_value());  // the seam really skipped the summary
    REQUIRE(a.method == IntervalMethod::Conformal);
    REQUIRE(a.note == without.note);
    REQUIRE(a.lower == without.lower);
    REQUIRE(a.upper == without.upper);
    REQUIRE(a.pit.has_value());
    INFO("ks " << a.pit->ks << " crit " << a.pit->ks_critical_5pct);
    REQUIRE(a.pit->ks > a.pit->ks_critical_5pct);  // under-predicting model: PITs pile up near 1
    REQUIRE(a.pit->bins[9] > a.pit->bins[0]);
}
