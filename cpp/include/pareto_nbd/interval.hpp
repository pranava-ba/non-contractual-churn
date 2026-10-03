#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/ingest.hpp"

namespace pareto_nbd {

// What the user asked for. Stored verbatim in jobs.interval_mode.
enum class IntervalMode { Auto, Conformal, Parametric, None };
// What the worker actually produced. Stored in jobs.interval_method (NULL for None).
enum class IntervalMethod { None, Parametric, Conformal };

inline constexpr double kIntervalCoverage = 0.90;
inline constexpr size_t kIntervalDraws = 500;
// Customers simulated per block, so memory is J x chunk rather than J x N.
inline constexpr size_t kIntervalChunk = 2000;
// Simulation is O(draws x customers), twice for the conformal backtest.
inline constexpr size_t kIntervalMaxCustomers = 100000;
inline constexpr size_t kMinCalibrationCustomers = 100;

std::optional<IntervalMode> ParseIntervalMode(const std::string& s);
std::string ToString(IntervalMode m);
std::string ToString(IntervalMethod m);

struct CountIntervals {
    IntervalMethod method = IntervalMethod::None;
    std::string note;  // non-empty when the result is not what was asked for
    // Per-customer bounds on the purchase COUNT over the horizon, parallel to the cohort.
    // 0.0 for customers whose closed-form forecast is unavailable. Empty when method == None.
    std::vector<double> lower, upper;
};

// Fits the population parameters for a cohort (the worker passes the amortized estimator).
using ParamFitter = std::function<ParetoNbdParams(const CustomerFeatures&)>;

// Closed-form P(alive) for every customer of `cohort` under `params`, NaN where the forecast is
// unavailable: ForecastOverflowError, or an x == 0 customer when WouldOverflow(params, 0) (the
// same cohort-level pre-filter the worker's scoring uses). Parallel to the cohort.
std::vector<double> AliveProbabilities(const ParetoNbdParams& params, const CustomerFeatures& cohort);

// Never throws: every failure degrades (conformal -> parametric -> none) with a note.
// Conformal calibrates with a temporal backtest of the same upload: ingest at
// as_of - horizon, fit with fit_params, simulate, and compare to the purchases that actually
// followed. The backtest always uses fit_params (the fast estimator), even when `params`
// came from the MCMC path. `cohort_alive` (optional) is AliveProbabilities(params, cohort),
// precomputed by a caller that needs it anyway (the worker scores with the same values), so the
// final cohort's P(alive) is not evaluated twice; a vector whose size does not match the cohort
// is ignored. The backtest's calibration cohort always computes its own.
CountIntervals ComputeCountIntervals(IntervalMode mode, const std::string& csv_path,
                                     const CustomerFeatures& cohort,
                                     const ParetoNbdParams& params, const ParamFitter& fit_params,
                                     double horizon_weeks, uint64_t seed = 12345,
                                     const std::vector<double>* cohort_alive = nullptr);

}  // namespace pareto_nbd
