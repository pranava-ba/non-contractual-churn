#include "pareto_nbd/interval.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <random>
#include <stdexcept>
#include <unordered_map>

#include "pareto_nbd/conformal.hpp"
#include "pareto_nbd/predictive.hpp"

namespace pareto_nbd {

std::optional<IntervalMode> ParseIntervalMode(const std::string& s) {
    if (s == "auto") return IntervalMode::Auto;
    if (s == "conformal") return IntervalMode::Conformal;
    if (s == "parametric") return IntervalMode::Parametric;
    if (s == "none") return IntervalMode::None;
    return std::nullopt;
}

std::string ToString(IntervalMode m) {
    switch (m) {
        case IntervalMode::Auto: return "auto";
        case IntervalMode::Conformal: return "conformal";
        case IntervalMode::Parametric: return "parametric";
        case IntervalMode::None: return "none";
    }
    return "auto";
}

std::string ToString(IntervalMethod m) {
    switch (m) {
        case IntervalMethod::Conformal: return "conformal";
        case IntervalMethod::Parametric: return "parametric";
        case IntervalMethod::None: return "";
    }
    return "";
}

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// SetPitSummaryEnabledForTest's switch.
std::atomic<bool> g_pit_summary_enabled{true};

// Closed-form P(alive) per customer, NaN where the forecast is unavailable (same rule as the
// worker: ForecastOverflowError, plus the cohort-level pre-filter for x == 0 customers).
std::vector<double> AliveProbs(const ParetoNbdParams& params, const CustomerFeatures& c) {
    const bool zero_overflow = WouldOverflow(params, 0.0);
    std::vector<double> out(c.x.size(), kNaN);
    for (size_t i = 0; i < c.x.size(); ++i) {
        if (c.x[i] == 0.0 && zero_overflow) continue;
        try {
            out[i] = p_alive(params, c.x[i], c.t_x[i], c.T_cal[i]);
        } catch (const ForecastOverflowError&) {
        }
    }
    return out;
}

// J x (end - begin) draws for customers [begin, end). Unscorable customers get all zeros.
std::vector<std::vector<double>> SimulateChunk(const ParetoNbdParams& params,
                                               const CustomerFeatures& c,
                                               const std::vector<double>& alive, size_t begin,
                                               size_t end, double horizon,
                                               std::mt19937_64& rng) {
    std::vector<std::vector<double>> m(kIntervalDraws, std::vector<double>(end - begin, 0.0));
    for (size_t i = begin; i < end; ++i) {
        if (std::isnan(alive[i])) continue;
        auto d = SimulatePredictiveCounts(params, c.x[i], c.T_cal[i], horizon, alive[i],
                                          kIntervalDraws, rng);
        for (size_t j = 0; j < kIntervalDraws; ++j) m[j][i - begin] = d[j];
    }
    return m;
}

// Quantile levels of the central kIntervalCoverage band.
std::vector<double> BandLevels() {
    const double lo = (1.0 - kIntervalCoverage) / 2.0;
    return {lo, 1.0 - lo};
}

// Calibration PITs from the temporal backtest, or nullopt with `why` set.
std::optional<std::vector<double>> BacktestPits(const std::string& csv_path,
                                                const CustomerFeatures& cohort,
                                                const ParamFitter& fit_params,
                                                double horizon, uint64_t seed,
                                                std::string& why) {
    const int horizon_days = static_cast<int>(std::lround(horizon * 7.0));
    // The backtest cutoff is derived from the cohort's as-of date: an invalid one is reported as
    // such, never mistaken for a short upload.
    std::string cutoff;
    try {
        cutoff = ShiftIsoDate(cohort.as_of_date, -horizon_days);
    } catch (const IngestError&) {
        why = "the cohort's as-of date ('" + cohort.as_of_date +
              "') is not a valid YYYY-MM-DD date, so no backtest window could be placed";
        return std::nullopt;
    }
    CustomerFeatures cal;
    try {
        cal = ingest_csv(csv_path, cutoff);
    } catch (const IngestError& e) {
        const std::string what = e.what();
        if (what.find("no transactions on or before") != std::string::npos) {
            why = "the upload does not contain more than " +
                  std::to_string(static_cast<int>(horizon)) + " weeks of history";
        } else {
            why = "the backtest window could not be ingested (" + what + ")";
        }
        return std::nullopt;
    }
    if (cal.x.size() < kMinCalibrationCustomers) {
        why = "too few customers (" + std::to_string(cal.x.size()) + ") had history before the " +
              std::to_string(static_cast<int>(horizon)) + "-week backtest window";
        return std::nullopt;
    }
    std::unordered_map<std::string, double> x_full;
    x_full.reserve(cohort.customer_id.size());
    for (size_t i = 0; i < cohort.customer_id.size(); ++i) {
        x_full[cohort.customer_id[i]] = cohort.x[i];
    }

    const ParetoNbdParams cal_params = fit_params(cal);
    const std::vector<double> alive = AliveProbs(cal_params, cal);
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> unif(0.0, 1.0);

    std::vector<double> pits;
    for (size_t b = 0; b < cal.x.size(); b += kIntervalChunk) {
        const size_t e = std::min(b + kIntervalChunk, cal.x.size());
        // Keep only scorable customers that also appear in the full cohort.
        std::vector<size_t> keep;
        for (size_t i = b; i < e; ++i) {
            if (!std::isnan(alive[i]) && x_full.count(cal.customer_id[i])) keep.push_back(i);
        }
        if (keep.empty()) continue;
        auto draws = SimulateChunk(cal_params, cal, alive, b, e, horizon, rng);
        std::vector<std::vector<double>> sel(kIntervalDraws, std::vector<double>(keep.size()));
        std::vector<double> y(keep.size()), tie(keep.size());
        for (size_t k = 0; k < keep.size(); ++k) {
            for (size_t j = 0; j < kIntervalDraws; ++j) sel[j][k] = draws[j][keep[k] - b];
            // Outcome = repeat purchases that actually happened after the cutoff.
            y[k] = x_full[cal.customer_id[keep[k]]] - cal.x[keep[k]];
            tie[k] = unif(rng);
        }
        auto p = randomized_pit(sel, y, tie);
        pits.insert(pits.end(), p.begin(), p.end());
    }
    ClipPitsToUnitInterval(pits);
    if (pits.size() < kMinCalibrationCustomers) {
        why = "too few scorable customers (" + std::to_string(pits.size()) +
              ") to calibrate against";
        return std::nullopt;
    }
    return pits;
}

// pits == nullptr -> raw (parametric) quantiles. Otherwise recalibrated (conformal) quantiles.
// The identity warp is a calibration set u = {0, 1}: quantile(u, p) == p exactly.
// `alive` is AliveProbs(params, c), computed once by the caller.
CountIntervals Quantiles(const ParetoNbdParams& params, const CustomerFeatures& c, double horizon,
                         uint64_t seed, const std::vector<double>* pits, IntervalMethod method,
                         const std::vector<double>& alive) {
    const std::vector<double> identity{0.0, 1.0};
    const std::vector<double>& u = pits ? *pits : identity;
    const std::vector<double> levels = BandLevels();
    std::mt19937_64 rng(seed + 1);

    CountIntervals out;
    out.method = method;
    out.lower.assign(c.x.size(), 0.0);
    out.upper.assign(c.x.size(), 0.0);
    for (size_t b = 0; b < c.x.size(); b += kIntervalChunk) {
        const size_t e = std::min(b + kIntervalChunk, c.x.size());
        auto draws = SimulateChunk(params, c, alive, b, e, horizon, rng);
        auto q = apply_conformal_warp(u, levels, draws);  // 2 x (e - b)
        for (size_t i = b; i < e; ++i) {
            if (std::isnan(alive[i])) continue;  // stays 0.0 / 0.0
            out.lower[i] = q[0][i - b];
            out.upper[i] = q[1][i - b];
        }
    }
    return out;
}

}  // namespace

void ClipPitsToUnitInterval(std::vector<double>& pits) {
    for (double& u : pits) {
        if (u < 0.0) u = 0.0;
        else if (u > 1.0) u = 1.0;  // NaN fails both comparisons and is left as is
    }
}

void SetPitSummaryEnabledForTest(bool enabled) { g_pit_summary_enabled.store(enabled); }

PitSummary SummarizePits(const std::vector<double>& pits) {
    if (pits.empty()) throw std::invalid_argument("SummarizePits: no PITs");
    for (double u : pits) {
        // !(0 <= u <= 1) also rejects NaN.
        if (!(u >= 0.0 && u <= 1.0)) {
            throw std::invalid_argument("SummarizePits: PIT outside [0,1] or NaN");
        }
    }
    PitSummary s;
    s.n = static_cast<int64_t>(pits.size());
    s.bins.assign(kPitBins, 0);
    for (double u : pits) {
        // Bin k is [k/kPitBins, (k+1)/kPitBins): floor(u * kPitBins), nudged so that the edges
        // compared are exactly the doubles k/kPitBins (u * 10 can round across an edge), and
        // u == 1.0 goes in the last bin.
        int k = static_cast<int>(std::floor(u * kPitBins));
        k = (std::min)((std::max)(k, 0), kPitBins - 1);
        while (k > 0 && u < static_cast<double>(k) / kPitBins) --k;
        while (k < kPitBins - 1 && u >= static_cast<double>(k + 1) / kPitBins) ++k;
        ++s.bins[static_cast<size_t>(k)];
    }
    std::vector<double> sorted(pits);
    std::sort(sorted.begin(), sorted.end());
    const double n = static_cast<double>(sorted.size());
    double d = 0.0;
    for (size_t i = 1; i <= sorted.size(); ++i) {
        d = (std::max)(d, static_cast<double>(i) / n - sorted[i - 1]);
        d = (std::max)(d, sorted[i - 1] - static_cast<double>(i - 1) / n);
    }
    s.ks = d;
    s.ks_critical_5pct = 1.36 / std::sqrt(n);
    return s;
}

std::vector<double> AliveProbabilities(const ParetoNbdParams& params,
                                       const CustomerFeatures& cohort) {
    return AliveProbs(params, cohort);
}

CountIntervals ComputeCountIntervals(IntervalMode mode, const std::string& csv_path,
                                     const CustomerFeatures& cohort,
                                     const ParetoNbdParams& params, const ParamFitter& fit_params,
                                     double horizon_weeks, uint64_t seed,
                                     const std::vector<double>* cohort_alive) {
    CountIntervals none;
    if (mode == IntervalMode::None) return none;
    if (cohort.x.size() > kIntervalMaxCustomers) {
        none.note = "Cohort has " + std::to_string(cohort.x.size()) + " customers, above the " +
                    std::to_string(kIntervalMaxCustomers) +
                    "-customer limit for CLV ranges - showing point estimates only.";
        return none;
    }
    try {
        // The final cohort's P(alive): the caller's precomputed values when they fit the cohort,
        // otherwise evaluated here (once, for whichever method ends up running).
        std::vector<double> own_alive;
        if (cohort_alive == nullptr || cohort_alive->size() != cohort.x.size()) {
            own_alive = AliveProbs(params, cohort);
            cohort_alive = &own_alive;
        }
        std::string fallback_reason;
        if (mode == IntervalMode::Auto || mode == IntervalMode::Conformal) {
            try {
                auto pits = BacktestPits(csv_path, cohort, fit_params, horizon_weeks, seed,
                                         fallback_reason);
                if (pits) {
                    CountIntervals r = Quantiles(params, cohort, horizon_weeks, seed, &*pits,
                                                 IntervalMethod::Conformal, *cohort_alive);
                    // The calibration diagnostic: the same raw (pre-warp) PITs, summarized. Read
                    // only, after the band is built, and a failure here only drops the summary.
                    if (g_pit_summary_enabled.load()) {
                        try {
                            r.pit = SummarizePits(*pits);
                        } catch (const std::exception&) {
                            r.pit.reset();
                        }
                    }
                    return r;
                }
            } catch (const std::exception& e) {
                fallback_reason = std::string("the calibration backtest failed (") + e.what() + ")";
            } catch (...) {
                fallback_reason = "the calibration backtest failed";
            }
        }
        CountIntervals r = Quantiles(params, cohort, horizon_weeks, seed, nullptr,
                                     IntervalMethod::Parametric, *cohort_alive);
        if (!fallback_reason.empty()) {
            r.note = "Calibrated range unavailable: " + fallback_reason +
                     ". Showing an uncalibrated model-based range instead.";
        }
        return r;
    } catch (const std::exception& e) {
        none.note = std::string("CLV range could not be computed (") + e.what() +
                    ") - showing point estimates only.";
        return none;
    } catch (...) {
        none.note = "CLV range could not be computed - showing point estimates only.";
        return none;
    }
}

}  // namespace pareto_nbd
