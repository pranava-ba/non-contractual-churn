# CLV Interval Modes (Conformal / Parametric / None) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the worker fit a CLV interval (today `clv_lower == clv_upper == clv_point`) and let the customer choose how, via a per-upload `interval_mode ∈ {auto, conformal, parametric, none}`.

**Architecture:** A pure simulator draws per-customer predictive purchase counts over the forecast horizon from the fitted population parameters (alive ~ Bernoulli(P(alive)); if alive, λ ~ Gamma(r+x, α+T), μ ~ Gamma(s, β+T), residual life ~ Exp(μ), N ~ Poisson(λ·min(life, h)); dead ⇒ 0). *Parametric* takes the 5%/95% quantiles of those draws directly. *Conformal* first runs a **temporal backtest on the same upload**: re-ingest the CSV as of `max_date − horizon`, fit, simulate, and compare with the purchases that actually happened in the last `horizon` weeks to get calibration PITs; the existing `apply_conformal_warp` then recalibrates the real forecast's quantiles (the Python `compare_conformal` recipe). The CLV interval is `ν̂ᵢ × count quantiles` (ν̂ᵢ = Gamma-Gamma posterior-mean spend, so spend uncertainty is not included). `auto` = conformal when feasible, else parametric with a note; `none` keeps today's point-only behaviour. Any interval failure degrades to the next-simpler mode with a user-facing `interval_note` and **never fails a job**.

**Tech Stack:** C++17 (Drogon, Catch2, Arrow, nlohmann_json), Postgres, SvelteKit + Vitest.

**Spec:** `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md` (§4.1 dashboard note on CLV intervals, §4.3 step 4 "Interval calibration")

## Global Constraints

- `db/schema.sql` is split on `;` by `ApplySchema` — **no semicolon anywhere inside SQL comments**.
- Windows build: C++ builds go through `vcvars64.bat` (`C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat`); tree is `cpp/build` (Ninja, no `Release/` dir). `--target unit_tests` does NOT relink `api_server`/`worker` — build those too before a live run. Kill api_server/worker before relinking.
- DB tests need Docker Desktop started by hand, then `docker compose up -d`; DB tests `SKIP` if Postgres is unreachable. Tests that enqueue on `kTestJobQueueKey` must dequeue what they push.
- Worker contract (`worker.hpp`): never crashes and never fails a job over an interval problem. Every `forecast_results` row is still written exactly once per customer.
- Units: `x, t_x, T_cal` are in weeks (from `ingest_csv`); the forecast horizon is `kForecastHorizonWeeks = 26.0` (worker.cpp).
- Interval coverage is fixed at 90% (5%/95% quantiles); not user-configurable in this phase.
- Python edits via heredoc mangle literal `\n` — use the Edit tool for C++ string literals.
- Frontend: `cd frontend && npm test` (add `-- --maxWorkers=2` if workers crash).

## Review Focus

1. Predictive simulator is **statistically correct**: Monte-Carlo mean equals closed-form `expected_purchases`; under the true parameters the 90% interval covers ≥ 85% of realized counts (Task 1, Task 3).
2. Conformal backtest uses **no future leakage**: calibration features come only from data ≤ cutoff; outcomes are `x_full − x_cal` (Task 3).
3. Short history (< horizon of data), tiny cohort, or oversized cohort → fallback with a note, job still `done` (Task 3, Task 4).
4. `interval_mode=none` and cohorts without an `amount` column behave exactly as before (Task 4).
5. Memory: draws are generated in chunks of customers, never a full J×N matrix for a big cohort (Task 3).
6. Invalid `interval_mode` → 400, not a silent default; refit keeps the source job's interval mode (Task 5).

## File Structure

| File | Responsibility |
|---|---|
| `cpp/include/pareto_nbd/predictive.hpp`, `cpp/src/predictive.cpp` (new) | Per-customer predictive count simulator |
| `cpp/include/pareto_nbd/ingest.hpp`, `cpp/src/ingest.cpp` (modify) | `CustomerFeatures::as_of_date`, `ShiftIsoDate` |
| `cpp/include/pareto_nbd/interval.hpp`, `cpp/src/interval.cpp` (new) | Mode parsing, parametric + conformal count intervals, fallback policy |
| `db/schema.sql` (modify) | `jobs.interval_mode / interval_method / interval_note` |
| `cpp/src/worker.cpp`, `cpp/include/pareto_nbd/worker.hpp` (modify) | Compute intervals, write `clv_lower/upper`, record method/note |
| `cpp/src/api_routes.cpp` (modify) | `interval_mode` on upload, fields on `GET /jobs/{id}`, refit carries mode |
| `cpp/CMakeLists.txt` (modify) | New sources and test files |
| `frontend/src/**` (modify) | Selector on upload page, interval badge/note on job view |
| `frontend/scripts/smoke.mjs`, spec, `CHANGELOG.md` (modify) | Live verification and docs |

---

### Task 1: Predictive count simulator

**Files:**
- Create: `cpp/include/pareto_nbd/predictive.hpp`, `cpp/src/predictive.cpp`
- Create: `cpp/tests/test_predictive.cpp`
- Modify: `cpp/CMakeLists.txt` (add `src/predictive.cpp` after `src/forecast.cpp`; add `tests/test_predictive.cpp` after `tests/test_forecast.cpp`)

**Interfaces:**
- Consumes: `ParetoNbdParams`, `p_alive`, `expected_purchases` from `pareto_nbd/forecast.hpp`.
- Produces: `std::vector<double> SimulatePredictiveCounts(const ParetoNbdParams& params, double x, double T, double horizon, double p_alive_value, size_t n_draws, std::mt19937_64& rng);`

- [ ] **Step 1: Write the failing test** — `cpp/tests/test_predictive.cpp`

```cpp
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
```

- [ ] **Step 2: Run to verify it fails.** Add the two CMake entries first, then from a `vcvars64.bat` shell: `cmake --build cpp/build --target unit_tests`. Expected: compile error, `pareto_nbd/predictive.hpp` not found.

- [ ] **Step 3: Implement** — `cpp/include/pareto_nbd/predictive.hpp`

```cpp
#pragma once
#include <cstddef>
#include <random>
#include <vector>
#include "pareto_nbd/forecast.hpp"

namespace pareto_nbd {

// Draws n_draws samples of ONE customer's purchase count in (T, T + horizon], given the
// population parameters and the customer's history (x repeat purchases, observed for T weeks).
// p_alive_value is the customer's closed-form P(alive) (forecast.hpp) so the alive/dead split is
// exact. If alive, lambda ~ Gamma(r + x, rate alpha + T) and mu ~ Gamma(s, rate beta + T)
// (independent -- the posterior of the "still alive at T" branch), the residual lifetime is
// Exp(mu) (memoryless), and N ~ Poisson(lambda * min(life, horizon)). A dead customer makes no
// further purchases, so no (lambda, mu) draw is needed for that branch.
std::vector<double> SimulatePredictiveCounts(const ParetoNbdParams& params, double x, double T,
                                             double horizon, double p_alive_value,
                                             size_t n_draws, std::mt19937_64& rng);

}  // namespace pareto_nbd
```

`cpp/src/predictive.cpp`:

```cpp
#include "pareto_nbd/predictive.hpp"

#include <algorithm>

namespace pareto_nbd {

std::vector<double> SimulatePredictiveCounts(const ParetoNbdParams& params, double x, double T,
                                             double horizon, double p_alive_value,
                                             size_t n_draws, std::mt19937_64& rng) {
    std::vector<double> out(n_draws, 0.0);
    std::bernoulli_distribution alive(std::clamp(p_alive_value, 0.0, 1.0));
    // std::gamma_distribution takes (shape, SCALE); our posteriors are parameterised by rate.
    std::gamma_distribution<double> lambda_dist(params.r + x, 1.0 / (params.alpha + T));
    std::gamma_distribution<double> mu_dist(params.s, 1.0 / (params.beta + T));
    for (double& o : out) {
        if (!alive(rng)) continue;
        const double lambda = lambda_dist(rng);
        const double mu = mu_dist(rng);
        double life = horizon;
        if (mu > 0.0) {
            life = std::min(std::exponential_distribution<double>(mu)(rng), horizon);
        }
        const double mean = lambda * life;
        if (mean <= 0.0) continue;
        o = static_cast<double>(std::poisson_distribution<long>(mean)(rng));
    }
    return out;
}

}  // namespace pareto_nbd
```

- [ ] **Step 4: Run to verify it passes.** `cmake --build cpp/build --target unit_tests` then `cpp/build/unit_tests.exe "[predictive]"`. Expected: 3 test cases pass. If the mean test fails by more than 5%, the posterior formulas above are wrong — do not loosen the tolerance; re-derive.

- [ ] **Step 5: Commit**

```bash
git add cpp/include/pareto_nbd/predictive.hpp cpp/src/predictive.cpp cpp/tests/test_predictive.cpp cpp/CMakeLists.txt
git commit -m "feat(cpp): predictive count simulator for Pareto/NBD customers"
```

---

### Task 2: Ingest exposes the as-of date; date shifting helper

**Files:**
- Modify: `cpp/include/pareto_nbd/ingest.hpp` (struct + declaration), `cpp/src/ingest.cpp`
- Test: `cpp/tests/test_ingest.cpp`

**Interfaces:**
- Produces: `CustomerFeatures::as_of_date` (`std::string`, "YYYY-MM-DD", the as-of day used) and `std::string ShiftIsoDate(const std::string& iso, int days);` (throws `IngestError` on a malformed date).

- [ ] **Step 1: Write the failing tests** — append to `cpp/tests/test_ingest.cpp` (match the file's existing includes; it already includes ingest.hpp and Catch2)

```cpp
TEST_CASE("ShiftIsoDate moves a date by whole days across month and year ends", "[ingest]") {
    REQUIRE(pareto_nbd::ShiftIsoDate("2024-03-01", -1) == "2024-02-29");
    REQUIRE(pareto_nbd::ShiftIsoDate("2023-12-31", 1) == "2024-01-01");
    REQUIRE(pareto_nbd::ShiftIsoDate("2024-03-01", -182) == "2023-09-01");
    REQUIRE_THROWS_AS(pareto_nbd::ShiftIsoDate("not-a-date", 1), pareto_nbd::IngestError);
}
```

And, in the same file, a test that `as_of_date` is populated. Use the same temp-CSV helper the file already uses for its other ingest tests (look at the first `ingest_csv` test and copy its write-file idiom); the CSV must contain `A,2024-01-01` and `A,2024-01-29`:

```cpp
// after ingesting that CSV with no as_of argument:
REQUIRE(features.as_of_date == "2024-01-29");
// and with as_of "2024-01-10":
REQUIRE(pareto_nbd::ingest_csv(path, "2024-01-10").as_of_date == "2024-01-10");
```

- [ ] **Step 2: Run to verify failure.** `cmake --build cpp/build --target unit_tests`. Expected: compile errors (`as_of_date`, `ShiftIsoDate` undeclared).

- [ ] **Step 3: Implement.** In `ingest.hpp` add `std::string as_of_date;` as the last member of `CustomerFeatures` and declare `std::string ShiftIsoDate(const std::string& iso, int days);` before the closing namespace. In `ingest.cpp` add `#include <chrono>` and `#include <cstdio>`; inside the anonymous namespace after `ParseIsoDateToDays`:

```cpp
std::string DaysToIsoDate(int64_t days) {
    using namespace std::chrono;
    const year_month_day ymd{sys_days{std::chrono::days{days}}};
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", static_cast<int>(ymd.year()),
                  static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()));
    return buf;
}
```

After the anonymous namespace closes (before `ingest_csv`):

```cpp
std::string ShiftIsoDate(const std::string& iso, int days) {
    return DaysToIsoDate(ParseIsoDateToDays(iso) + days);
}
```

In `ingest_csv`, right after `result.has_monetary = raw.has_monetary;` add `result.as_of_date = DaysToIsoDate(as_of_day);`.

- [ ] **Step 4: Run to verify pass.** Build `unit_tests`, run `cpp/build/unit_tests.exe "[ingest]"`. Expected: all pass, including the pre-existing ingest tests.

- [ ] **Step 5: Commit**

```bash
git add cpp/include/pareto_nbd/ingest.hpp cpp/src/ingest.cpp cpp/tests/test_ingest.cpp
git commit -m "feat(cpp): ingest records as_of_date, add ShiftIsoDate"
```

---

### Task 3: Interval engine (parse, parametric, conformal backtest, fallback)

**Files:**
- Create: `cpp/include/pareto_nbd/interval.hpp`, `cpp/src/interval.cpp`, `cpp/tests/test_interval.cpp`
- Modify: `cpp/CMakeLists.txt` (add `src/interval.cpp` after `src/predictive.cpp`; `tests/test_interval.cpp` after `tests/test_predictive.cpp`)

**Interfaces:**
- Consumes: `SimulatePredictiveCounts` (Task 1); `CustomerFeatures::as_of_date`, `ShiftIsoDate`, `ingest_csv(path, as_of)` (Task 2); `randomized_pit`, `apply_conformal_warp` (conformal.hpp); `p_alive`, `WouldOverflow`, `ForecastOverflowError` (forecast.hpp).
- Produces (all in `pareto_nbd`):
  - `enum class IntervalMode { Auto, Conformal, Parametric, None };`
  - `enum class IntervalMethod { None, Parametric, Conformal };`
  - `std::optional<IntervalMode> ParseIntervalMode(const std::string&);` accepts `auto|conformal|parametric|none`
  - `std::string ToString(IntervalMode);` `std::string ToString(IntervalMethod);` (`""` for `None`)
  - `struct CountIntervals { IntervalMethod method = IntervalMethod::None; std::string note; std::vector<double> lower, upper; };` — `lower`/`upper` parallel to `cohort` (0.0 for unscorable customers); both empty when `method == None`.
  - `using ParamFitter = std::function<ParetoNbdParams(const CustomerFeatures&)>;`
  - `CountIntervals ComputeCountIntervals(IntervalMode mode, const std::string& csv_path, const CustomerFeatures& cohort, const ParetoNbdParams& params, const ParamFitter& fit_params, double horizon_weeks, uint64_t seed = 12345);` — never throws.
  - Constants: `kIntervalCoverage = 0.90`, `kIntervalDraws = 500`, `kIntervalChunk = 2000`, `kIntervalMaxCustomers = 100000`, `kMinCalibrationCustomers = 100`.

- [ ] **Step 1: Write the failing tests** — `cpp/tests/test_interval.cpp`

```cpp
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
```

- [ ] **Step 2: Run to verify failure.** Add CMake entries, build `unit_tests`. Expected: `pareto_nbd/interval.hpp` not found.

- [ ] **Step 3: Implement** — `cpp/include/pareto_nbd/interval.hpp`

```cpp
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

// Never throws: every failure degrades (conformal -> parametric -> none) with a note.
// Conformal calibrates with a temporal backtest of the same upload: ingest at
// as_of - horizon, fit with fit_params, simulate, and compare to the purchases that actually
// followed. The backtest always uses fit_params (the fast estimator), even when `params`
// came from the MCMC path.
CountIntervals ComputeCountIntervals(IntervalMode mode, const std::string& csv_path,
                                     const CustomerFeatures& cohort,
                                     const ParetoNbdParams& params, const ParamFitter& fit_params,
                                     double horizon_weeks, uint64_t seed = 12345);

}  // namespace pareto_nbd
```

`cpp/src/interval.cpp`:

```cpp
#include "pareto_nbd/interval.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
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
    CustomerFeatures cal;
    try {
        cal = ingest_csv(csv_path, ShiftIsoDate(cohort.as_of_date, -horizon_days));
    } catch (const IngestError& e) {
        why = "the upload does not contain more than " + std::to_string(static_cast<int>(horizon)) +
              " weeks of history";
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
    if (pits.size() < kMinCalibrationCustomers) {
        why = "too few scorable customers (" + std::to_string(pits.size()) +
              ") to calibrate against";
        return std::nullopt;
    }
    return pits;
}

// pits == nullptr -> raw (parametric) quantiles. Otherwise recalibrated (conformal) quantiles.
// The identity warp is a calibration set u = {0, 1}: quantile(u, p) == p exactly.
CountIntervals Quantiles(const ParetoNbdParams& params, const CustomerFeatures& c, double horizon,
                         uint64_t seed, const std::vector<double>* pits, IntervalMethod method) {
    const std::vector<double> alive = AliveProbs(params, c);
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

CountIntervals ComputeCountIntervals(IntervalMode mode, const std::string& csv_path,
                                     const CustomerFeatures& cohort,
                                     const ParetoNbdParams& params, const ParamFitter& fit_params,
                                     double horizon_weeks, uint64_t seed) {
    CountIntervals none;
    if (mode == IntervalMode::None) return none;
    if (cohort.x.size() > kIntervalMaxCustomers) {
        none.note = "Cohort has " + std::to_string(cohort.x.size()) + " customers, above the " +
                    std::to_string(kIntervalMaxCustomers) +
                    "-customer limit for CLV ranges - showing point estimates only.";
        return none;
    }
    try {
        std::string fallback_reason;
        if (mode == IntervalMode::Auto || mode == IntervalMode::Conformal) {
            try {
                auto pits = BacktestPits(csv_path, cohort, fit_params, horizon_weeks, seed,
                                         fallback_reason);
                if (pits) {
                    return Quantiles(params, cohort, horizon_weeks, seed, &*pits,
                                     IntervalMethod::Conformal);
                }
            } catch (const std::exception& e) {
                fallback_reason = std::string("the calibration backtest failed (") + e.what() + ")";
            }
        }
        CountIntervals r = Quantiles(params, cohort, horizon_weeks, seed, nullptr,
                                     IntervalMethod::Parametric);
        if (!fallback_reason.empty()) {
            r.note = "Calibrated range unavailable: " + fallback_reason +
                     ". Showing an uncalibrated model-based range instead.";
        }
        return r;
    } catch (const std::exception& e) {
        none.note = std::string("CLV range could not be computed (") + e.what() +
                    ") - showing point estimates only.";
        return none;
    }
}

}  // namespace pareto_nbd
```

- [ ] **Step 4: Run to verify pass.** Build `unit_tests`, run `cpp/build/unit_tests.exe "[interval]"`. Expected: 6 test cases pass. If the coverage test lands below 0.85, the simulator or the cal/full outcome alignment is wrong — debug (print `y`, `lower`, `upper` for the first 20 customers) before touching the threshold. Then run the full `unit_tests.exe` and confirm nothing else regressed.

- [ ] **Step 5: Commit**

```bash
git add cpp/include/pareto_nbd/interval.hpp cpp/src/interval.cpp cpp/tests/test_interval.cpp cpp/CMakeLists.txt
git commit -m "feat(cpp): CLV interval engine with parametric and conformal-backtest modes"
```

---

### Task 4: Schema and worker wiring

**Files:**
- Modify: `db/schema.sql` (append after the fit-selection block)
- Modify: `cpp/include/pareto_nbd/worker.hpp`, `cpp/src/worker.cpp`
- Test: `cpp/tests/test_worker.cpp`

**Interfaces:**
- Consumes: `ComputeCountIntervals`, `CountIntervals`, `ParseIntervalMode`, `ToString` (Task 3).
- Produces: `jobs.interval_mode TEXT NOT NULL DEFAULT 'auto'`, `jobs.interval_method TEXT NULL`, `jobs.interval_note TEXT NULL`; `ScoreCohortAndWriteResults(job_id, db, cohort, params, const CountIntervals* intervals = nullptr)`.

- [ ] **Step 1: Write the failing tests** — append to `cpp/tests/test_worker.cpp` (reuse `kSmallCsv`, `SetEnvW`, `LocalDiskStorage` idioms from the MCMC tests above; add `#include "pareto_nbd/interval.hpp"` at the top)

```cpp
namespace {
std::string InsertJobWithIntervalMode(drogon::orm::DbClientPtr db, const std::string& key,
                                      const std::string& interval_mode) {
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode, interval_mode) "
        "VALUES ($1::uuid, 'queued', $2, 'fast', $3) RETURNING id",
        pareto_nbd::kDefaultBusinessId, key, interval_mode);
    return rows[0]["id"].as<std::string>();
}
}  // namespace

TEST_CASE("interval_mode=auto on a short upload records a parametric fallback with a note",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-auto.csv", kSmallCsv);
    std::string job_id = InsertJobWithIntervalMode(db, "uploads/interval-auto.csv", "auto");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].as<std::string>() == "parametric");
    REQUIRE_FALSE(j[0]["interval_note"].isNull());
    auto r = db->execSqlSync(
        "SELECT count(*) FILTER (WHERE clv_upper > clv_lower) AS wide, "
        "count(*) FILTER (WHERE clv_lower > clv_point OR clv_upper < clv_point) AS bad "
        "FROM forecast_results WHERE job_id=$1::uuid", job_id);
    REQUIRE(r[0]["wide"].as<long>() > 0);
    REQUIRE(r[0]["bad"].as<long>() == 0);  // the point estimate always sits inside its range
}

TEST_CASE("interval_mode=none keeps lower == upper == point and records no method",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-none.csv", kSmallCsv);
    std::string job_id = InsertJobWithIntervalMode(db, "uploads/interval-none.csv", "none");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].isNull());
    REQUIRE(j[0]["interval_note"].isNull());
    auto r = db->execSqlSync(
        "SELECT count(*) FILTER (WHERE clv_upper <> clv_lower OR clv_lower <> clv_point) AS moved "
        "FROM forecast_results WHERE job_id=$1::uuid", job_id);
    REQUIRE(r[0]["moved"].as<long>() == 0);
}
```

- [ ] **Step 2: Run to verify failure.** Docker Desktop up, `docker compose up -d`, build `unit_tests`, run `cpp/build/unit_tests.exe "[worker][interval]"`. Expected: SQL error, column `interval_mode` does not exist.

- [ ] **Step 3: Implement.**

`db/schema.sql` — append (no semicolons in comments):

```sql
-- CLV interval selection. interval_mode is what the user asked for (auto, conformal, parametric
-- or none). interval_method is what the worker produced (conformal or parametric, NULL when no
-- interval was fitted). interval_note explains a fallback or a skipped interval.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS interval_mode TEXT NOT NULL DEFAULT 'auto' CHECK (interval_mode IN ('auto','conformal','parametric','none'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS interval_method TEXT CHECK (interval_method IN ('conformal','parametric'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS interval_note TEXT;
```

`worker.hpp`: add `#include "pareto_nbd/interval.hpp"` and change the declaration to

```cpp
void ScoreCohortAndWriteResults(const std::string& job_id, drogon::orm::DbClientPtr db,
                                 const CustomerFeatures& cohort, const ParetoNbdParams& params,
                                 const CountIntervals* intervals = nullptr);
```

and extend its doc comment: "When `intervals` is non-null with a method other than None, a scorable customer with CLV gets `clv_lower/upper = nu * count bounds`, widened to include `clv_point`; otherwise lower == upper == point."

`worker.cpp`: add the matching `const CountIntervals* intervals` parameter to the definition, and replace

```cpp
        // No conformal interval is fitted in this phase: lower/upper collapse to the point.
        double clv_lower = clv_point;
        double clv_upper = clv_point;
```

with

```cpp
        // Without an interval (mode none, or it could not be computed) lower/upper collapse to
        // the point. Otherwise the range is the count band scaled by the posterior-mean spend nu,
        // widened to contain the point estimate (E[N] can sit above a skewed count's upper
        // quantile).
        double clv_lower = clv_point;
        double clv_upper = clv_point;
        if (scored && have_clv && intervals != nullptr &&
            intervals->method != IntervalMethod::None) {
            clv_lower = std::min(nu[i] * intervals->lower[i], clv_point);
            clv_upper = std::max(nu[i] * intervals->upper[i], clv_point);
        }
```

(add `#include <algorithm>`). In `ProcessOneJobUnguarded`: change the SELECT to `"SELECT upload_path, fit_mode, interval_mode FROM jobs WHERE id = $1::uuid"`, add

```cpp
    const IntervalMode interval_mode =
        ParseIntervalMode(job_rows[0]["interval_mode"].as<std::string>()).value_or(IntervalMode::Auto);
```

Factor the amortized fit into a lambda defined before the `if (decision.method == ...)` block:

```cpp
    const ParamFitter fit_amortized = [](const CustomerFeatures& c) {
        AmortizedModel model(std::string(PROJECT_MODELS_DIR) + "/amortizer_mlp.onnx",
                              std::string(PROJECT_MODELS_DIR) + "/amortizer_scalers.json");
        auto a = model.predict(cohort_features(c.x, c.t_x, c.T_cal));
        return ParetoNbdParams{a.r, a.alpha, a.s, a.beta};
    };
```

replace the body of `if (!have_params) { ... }` with `params = fit_amortized(cohort);`, and then replace the `ScoreCohortAndWriteResults(job_id, db, cohort, params);` call and the final UPDATE with:

```cpp
    const CountIntervals intervals = ComputeCountIntervals(
        interval_mode, csv_path, cohort, params, fit_amortized, kForecastHorizonWeeks);
    ScoreCohortAndWriteResults(job_id, db, cohort, params, &intervals);

    db->execSqlSync(
        "UPDATE jobs SET status = 'done', completed_at = now(), fit_method = $2, "
        "fit_note = NULLIF($3, ''), mcmc_draws_path = NULLIF($4, ''), "
        "interval_method = NULLIF($5, ''), interval_note = NULLIF($6, '') WHERE id = $1::uuid",
        job_id, fit_method, fit_note, draws_key, ToString(intervals.method), intervals.note);
```

Add `#include "pareto_nbd/interval.hpp"` (via worker.hpp it is already included).

- [ ] **Step 4: Run to verify pass.** Build `unit_tests`, `api_server`, `worker`; run the full `cpp/build/unit_tests.exe`. Expected: the two new tests pass and every pre-existing worker test still passes (they use the default `auto` mode on 3-customer CSVs, which now falls back to parametric — their assertions on `clv_point`, `p_alive`, `data_quality` are unaffected; if one asserts `clv_lower == clv_upper`, update that assertion and say so in the commit message).

- [ ] **Step 5: Commit**

```bash
git add db/schema.sql cpp/include/pareto_nbd/worker.hpp cpp/src/worker.cpp cpp/tests/test_worker.cpp
git commit -m "feat(worker): fit CLV intervals per job interval_mode and record method/note"
```

---

### Task 5: API surface

**Files:**
- Modify: `cpp/src/api_routes.cpp` (upload handler ~L190-215, `GET /jobs/{id}` ~L245-262, refit ~L283-312)
- Test: `cpp/tests/test_uploads_endpoint.cpp`, `cpp/tests/test_jobs_endpoint.cpp`, `cpp/tests/test_refit_endpoint.cpp`

**Interfaces:**
- Consumes: `ParseIntervalMode`, `ToString(IntervalMode)` (Task 3), the Task 4 columns.
- Produces: `POST /uploads?interval_mode=…` (default `auto`; 400 `"interval_mode must be one of: auto, conformal, parametric, none"`); `GET /jobs/{id}` adds `interval_mode`, `interval_method` (nullable), `interval_note` (nullable); refit inherits the source job's `interval_mode`.

- [ ] **Step 1: Write the failing tests.** In `test_uploads_endpoint.cpp`, mirror the two existing `fit_mode` tests (L169-208) with `interval_mode`: one posts `?interval_mode=parametric` and `?interval_mode=none` plus a no-parameter upload and asserts `SELECT interval_mode FROM jobs` returns `parametric`, `none`, `auto`; one posts `?interval_mode=bogus` and asserts status 400 with `{"error": "interval_mode must be one of: auto, conformal, parametric, none"}`. In `test_jobs_endpoint.cpp` extend the insert at L68 to set `interval_mode='conformal', interval_method='conformal', interval_note='n'` and assert the three JSON fields come back (`interval_method`/`interval_note` are `null` for a fresh queued job). In `test_refit_endpoint.cpp`, insert the source job with `interval_mode='parametric'` and assert the new job row has `interval_mode == 'parametric'`.

- [ ] **Step 2: Run to verify failure.** Build `unit_tests`; `cpp/build/unit_tests.exe "[api]"`. Expected: the new assertions fail (400 not returned, fields absent).

- [ ] **Step 3: Implement.** Upload handler, after the `fit_mode` validation block:

```cpp
            std::string imode_str = req->getParameter("interval_mode");
            if (imode_str.empty()) imode_str = "auto";
            auto imode = pareto_nbd::ParseIntervalMode(imode_str);
            if (!imode) {
                callback(JsonResponse(
                    {{"error", "interval_mode must be one of: auto, conformal, parametric, none"}},
                    drogon::k400BadRequest));
                return;
            }
```

and change the INSERT to `"INSERT INTO jobs (business_id, status, upload_path, fit_mode, interval_mode) VALUES ($1::uuid, 'queued', $2, $3, $4) RETURNING id"` with the extra argument `pareto_nbd::ToString(*imode)`. Add `#include "pareto_nbd/interval.hpp"` at the top if not transitively present. `GET /jobs/{id}`: add `interval_mode, interval_method, interval_note` to the SELECT and, next to the `fit_*` lines, `body["interval_mode"] = rows[0]["interval_mode"].as<std::string>(); body["interval_method"] = nullable("interval_method"); body["interval_note"] = nullable("interval_note");`. Refit: change the first SELECT to `"SELECT status, upload_path, fit_method, interval_mode FROM jobs WHERE id = $1::uuid"` and the INSERT to `"INSERT INTO jobs (business_id, status, upload_path, fit_mode, interval_mode, source_job_id) VALUES ($1::uuid, 'queued', $2, 'mcmc', $3, $4::uuid) RETURNING id"` with arguments `kDefaultBusinessId, rows[0]["upload_path"].as<std::string>(), rows[0]["interval_mode"].as<std::string>(), id`.

- [ ] **Step 4: Run to verify pass.** Build all three targets; run the full `unit_tests.exe`. Expected: all pass.

- [ ] **Step 5: Commit**

```bash
git add cpp/src/api_routes.cpp cpp/tests/test_uploads_endpoint.cpp cpp/tests/test_jobs_endpoint.cpp cpp/tests/test_refit_endpoint.cpp
git commit -m "feat(api): interval_mode on upload, interval fields on GET /jobs/{id}, refit inherits mode"
```

---

### Task 6: Frontend, smoke test, docs

**Files:**
- Modify: `frontend/src/lib/types.ts`, `frontend/src/lib/api.ts`, `frontend/src/routes/+page.svelte`, `frontend/src/lib/components/JobView.svelte`
- Modify: `frontend/tests/api.test.ts`, `frontend/tests/job-view.test.ts`, `frontend/tests/job-page.test.ts`, `frontend/tests/poller.test.ts`
- Modify: `frontend/scripts/smoke.mjs`, `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md`, `CHANGELOG.md`

**Interfaces:**
- Consumes: the Task 5 API fields.
- Produces: `IntervalMode = 'auto' | 'conformal' | 'parametric' | 'none'`, `IntervalMethod = 'conformal' | 'parametric'`; `api.uploadCsv(file, fitMode = 'auto', intervalMode = 'auto')`.

- [ ] **Step 1: Write the failing tests.** `api.test.ts`: change the expected URLs (`'/api/uploads?fit_mode=auto'` → `'/api/uploads?fit_mode=auto&interval_mode=auto'`; the `mcmc` one → `'/api/uploads?fit_mode=mcmc&interval_mode=auto'`) and add a case `uploadCsv(file, 'fast', 'conformal')` expecting `'/api/uploads?fit_mode=fast&interval_mode=conformal'`. In `job-view.test.ts` add: a job with `interval_method: 'conformal'` renders text matching `/Calibrated/` inside `data-testid="interval-info"`; `interval_method: 'parametric'` renders `/Model-based/`; `interval_method: null` with `interval_mode: 'none'` renders no `interval-info` element; and an `interval_note` is displayed. Add `interval_mode: 'auto', interval_method: null, interval_note: null` to the job fixtures in `job-view.test.ts` (L25), `job-page.test.ts` (L59) and `poller.test.ts` (L10) so they typecheck.

- [ ] **Step 2: Run to verify failure.** `cd frontend && npm test`. Expected: the new assertions fail, type errors on the fixtures.

- [ ] **Step 3: Implement.**
  - `types.ts`: add `export type IntervalMode = 'auto' | 'conformal' | 'parametric' | 'none'; export type IntervalMethod = 'conformal' | 'parametric';` and to `JobInfo`: `interval_mode: IntervalMode; interval_method: IntervalMethod | null; interval_note: string | null;`.
  - `api.ts`: import `IntervalMode`; `uploadCsv: (file: File, fitMode: FitMode = 'auto', intervalMode: IntervalMode = 'auto') => call<{ job_id: string }>(`/api/uploads?fit_mode=${fitMode}&interval_mode=${intervalMode}`, {...same init...})`.
  - `+page.svelte`: `let intervalMode = $state<IntervalMode>('auto');` pass it to `api.uploadCsv(file, fitMode, intervalMode)`, and add under the Precision label (hidden when `!hasAmount`, since CLV needs an amount column):

    ```svelte
    {#if hasAmount}
      <label class="precision">
        CLV range
        <select bind:value={intervalMode} disabled={busy}>
          <option value="auto">Automatic (calibrated when the data allows)</option>
          <option value="conformal">Calibrated (backtest on your history)</option>
          <option value="parametric">Model-based (fast, uncalibrated)</option>
          <option value="none">None (point estimates only)</option>
        </select>
      </label>
    {/if}
    ```
  - `JobView.svelte`: after the `fit-info` paragraph and `fit_note` line add

    ```svelte
    {#if job.interval_method}
      <p class="fit" data-testid="interval-info">
        CLV range: <strong>{job.interval_method === 'conformal'
          ? 'Calibrated (90%, backtested on your history)'
          : 'Model-based (90%, uncalibrated)'}</strong>
      </p>
    {/if}
    {#if job.interval_note}<p class="note">{job.interval_note}</p>{/if}
    ```
  - `smoke.mjs`: add a leg that uploads with `interval_mode=parametric`, waits for `done`, asserts `GET /jobs/{id}` reports `interval_method === 'parametric'` and that `/jobs/{id}/summary` has `has_clv_interval === true`; add a leg posting `interval_mode=bogus` expecting 400 (same shape as the existing `fit_mode=bogus` leg at L75-77).
  - Spec: in §4.1 replace the italic note's sentence "CLV intervals appear once the worker fits a conformal interval; until then the table shows point CLV only." with a description of the four modes and the temporal-backtest calibration; in §4.3 step 4 add one sentence that the conformal warp is calibrated by a temporal backtest of the upload itself (and note the PIT diagnostic can reuse those PITs later).
  - `CHANGELOG.md`: dated entry under today's worklog: interval modes added; method (simulator, backtest, warp); fallbacks; limits (`kIntervalMaxCustomers`, spend uncertainty excluded, backtest always uses the fast estimator).

- [ ] **Step 4: Verify.** `cd frontend && npm test` — expected all pass. Then the live run: `docker compose up -d`, build `unit_tests`, `api_server`, `worker` via `vcvars64.bat`, start `api_server` and `worker` from the same cwd, `node frontend/scripts/smoke.mjs` — expected all legs pass, including the new ones. Record the wall-clock time of an `auto` job on the 1,525-customer smoke upload in the CHANGELOG entry (it validates `kIntervalDraws = 500` and `kIntervalMaxCustomers`; adjust them and their tests if it is not "quick").

- [ ] **Step 5: Commit**

```bash
git add frontend docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md CHANGELOG.md
git commit -m "feat(frontend): CLV range selector and badge, smoke legs, docs"
```

---

## Self-Review

- **Spec coverage:** the spec's "CLV intervals appear once the worker fits a conformal interval" is delivered by Tasks 3-4; the three options requested (conformal, parametric, none) plus `auto` are selectable end-to-end (Tasks 4-6); the PIT diagnostic remains deferred but the backtest PITs are now computed and could feed it (noted in the spec edit).
- **Placeholders:** none; the one place that points at an existing idiom (Task 2's temp-CSV helper, Task 5's test mirroring) names the exact lines to copy.
- **Type consistency:** `CountIntervals{method, note, lower, upper}`, `ParamFitter`, `ComputeCountIntervals(mode, csv_path, cohort, params, fit_params, horizon_weeks, seed)`, `ToString(IntervalMethod)` returning `""` for `None` (consumed with `NULLIF(…, '')` in Task 4) and `SimulatePredictiveCounts(params, x, T, horizon, p_alive, n, rng)` are used identically in Tasks 1, 3, 4.
- **Known limitation to disclose, not fix:** when `fit_method == "mcmc"`, calibration PITs come from the amortized estimator's backtest while the interval applies to MCMC-fitted forecasts, so the warp is approximate in that combination.
