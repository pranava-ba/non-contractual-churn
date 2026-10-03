# PIT Calibration Diagnostic Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Show the user how well-calibrated the forecast model is on their own data: a PIT (probability integral transform) histogram with a Kolmogorov–Smirnov uniformity check on the dashboard, replacing the "deferred: needs a held-out future" note in the spec.

**Architecture:** The conformal CLV-interval work already runs a temporal backtest of the upload (re-ingest as of `max_date − 26 weeks`, fit, simulate predictive counts, compare with the purchases that actually followed) and computes randomized PITs of the observed counts under the predictive distribution. Those raw (pre-warp) PITs *are* the diagnostic: under a calibrated model they are Uniform(0,1). The interval engine therefore also returns a small summary of them (counts in 10 equal bins, n, KS statistic, 5% critical value); the worker stores it as JSON on the job in the same transaction that completes the job; `GET /jobs/{id}/summary` exposes it (`pit`: object or null); the dashboard renders a histogram with a flat expected-count reference line and a one-sentence plain-language verdict. When the backtest could not run (short history, too few customers, interval mode `parametric`/`none`, no CLV), `pit` is `null` and the UI says why in one line. No new computation path: the PITs are a by-product of what conformal already does.

**Tech Stack:** C++17 (Drogon, Catch2), Postgres, SvelteKit + ECharts (existing `Chart.svelte` / `chartOptions.ts`), Vitest.

**Spec:** `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md` (§4.1 dashboard note on the deferred PIT/calibration diagnostic).

## Global Constraints

- `db/schema.sql` is split on `;` by `ApplySchema` — no semicolon inside SQL comments; schema changes idempotent. **Any change to `db/schema.sql` requires bumping `kSchemaVersion` in `cpp/src/db.cpp` (or wherever the constant lives) AND updating the pinned hash/version in the schema pin test** — read that test first.
- Worker contract: `ProcessOneJob` never throws; interval/diagnostic failures never fail a job; every customer still gets exactly one `forecast_results` row; the done-flip is guarded and transactional (store the PIT summary in the SAME transaction/UPDATE as the done flip, like `has_clv`).
- API backward compatibility: existing fields keep names/types; new fields are additive.
- Windows build via `vcvars64.bat` (`C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat`), tree `cpp/build` (Ninja); build `unit_tests api_server worker`; kill api_server/worker before relinking. Docker Postgres/Redis are running; DB/Redis tests must RUN (0 skipped). Tests clean up the rows they create (use `cpp/tests/job_cleanup.hpp` `ScopedJobCleanup`); a full test run must leave the `jobs` row count unchanged. Tests use `kTestJobQueueKey`/`kTestSlowJobQueueKey` and dequeue what they push. Wrap `std::min/max` in parentheses if Windows macros bite.
- Frontend: `cd frontend && npm test` and `npm run check` (0 errors); smoke: `node frontend/scripts/smoke.mjs` (needs api_server + worker + `npm run dev`); kill every process you start.
- Honesty rules: the diagnostic must not overclaim. The PITs come from a backtest of the *fast* estimator fitted on the early window, so the verdict text must say it checks the model's calibration "on your earlier history", not the exact production fit (relevant when the job used MCMC).
- Do not change behaviour of the CLV intervals themselves.

## Review Focus

1. The reported PIT counts are the **raw** (pre-warp) randomized PITs from the backtest, in 10 equal-width bins on [0,1] with `u == 1.0` counted in the last bin; `sum(bins) == n`; KS statistic matches a brute-force computation in a test.
2. No future leakage and no change to interval output: with and without the PIT summary the intervals are byte-identical.
3. `pit` is null (not zeros, not an error) whenever the backtest did not run; legacy rows (no stored summary) also yield null.
4. Persistence is atomic with the done flip; a rolled-back job never exposes a PIT summary.
5. The UI never shows a verdict for tiny n (< `kMinPitSamples`, e.g. 100 — the same threshold as `kMinCalibrationCustomers`) and its wording matches the numbers (KS statistic vs critical value).

---

### Task 1: Backend — PIT summary from the conformal backtest, persisted and served

**Files:**
- Modify: `cpp/include/pareto_nbd/interval.hpp`, `cpp/src/interval.cpp` (compute and return the summary)
- Modify: `cpp/include/pareto_nbd/worker.hpp`, `cpp/src/worker.cpp` (persist with the done flip)
- Modify: `cpp/src/api_routes.cpp` (summary handler: `pit`)
- Modify: `db/schema.sql` + the schema version constant + the schema pin test (new column `jobs.pit_summary JSONB`, idempotent)
- Modify: `cpp/src/api_main.cpp` (small: the ApplySchema-exhaustion hint "a long-running transaction may be holding the tables" must only be appended when the failure is a lock timeout — `IsLockTimeoutError`; other errors print just the error)
- Tests: `cpp/tests/test_interval.cpp`, `cpp/tests/test_worker.cpp`, `cpp/tests/test_summary_endpoint.cpp`, `cpp/tests/test_db.cpp` (schema pin/version if needed)

**Interfaces:**
- Produces in `interval.hpp`:
  - `struct PitSummary { std::vector<int64_t> bins; /* size kPitBins = 10 */ int64_t n = 0; double ks = 0.0; double ks_critical_5pct = 0.0; };` and `inline constexpr int kPitBins = 10; inline constexpr int64_t kMinPitSamples = kMinCalibrationCustomers;`
  - `PitSummary SummarizePits(const std::vector<double>& pits);` (pure; throws `std::invalid_argument` on empty input or values outside [0,1] after clamping NaN → reject)
  - `CountIntervals` gains `std::optional<PitSummary> pit;` set only when the conformal backtest produced PITs (modes `auto`/`conformal` when feasible); `nullopt` otherwise.
- Produces in the API: `GET /jobs/{id}/summary` gains `"pit": null | {"bins":[10 ints],"n":int,"ks":number,"ks_critical_5pct":number,"calibrated":bool}` where `calibrated = ks <= ks_critical_5pct`; `ks_critical_5pct = 1.36 / sqrt(n)`.

- [ ] **Step 1: Failing tests.**
  - `SummarizePits`: a hand-built vector with known bin membership (including exact 0.0, 0.1 boundaries and exactly 1.0 → last bin) gives the expected `bins`; `sum(bins)==n`; the KS statistic equals a brute-force `max_i max(i/n - u_(i), u_(i) - (i-1)/n)` computed in the test; an exactly-uniform grid gives a tiny KS and `ks <= ks_critical_5pct`; a point mass at 0.5 (n = 200) gives a large KS and `calibrated == false` in the API layer; empty input throws; a NaN throws.
  - `ComputeCountIntervals` conformal mode on the synthetic cohort used in the existing conformal test returns `pit` with `n == number of PITs used` and `bins` summing to `n`; parametric/none modes and the fallback-to-parametric case return `nullopt`; intervals are byte-identical to the pre-change values (compare against a run where the summary is ignored — e.g. assert equality with the existing expectations or between two calls).
  - Worker: a job whose upload supports the conformal backtest (reuse the synthetic CSV generator pattern from `test_interval.cpp`; put it in a shared test helper header if it is not already shareable) ends `done` with `jobs.pit_summary` populated; a tiny CSV (backtest infeasible) ends `done` with `pit_summary IS NULL`; interval mode `none` → NULL; a job that is reaped/failed has NULL.
  - Summary endpoint: a done job with a stored summary returns the exact JSON object above (`calibrated` computed from ks and critical value); a done job without one returns `"pit": null`; queued/failed behaviours unchanged (404 as today).
  - `api_main` hint wording: unit-test the helper that builds the exhaustion message (hint only for lock timeouts).
- [ ] **Step 2: Run to verify failure.**
- [ ] **Step 3: Implement.** `BacktestPits` already returns the raw PITs — compute `SummarizePits` on them inside `ComputeCountIntervals` right where the conformal result is built, attach to the result; keep the existing fallback/never-throws behaviour (a failure in `SummarizePits` degrades to `nullopt`, never fails the interval). Persist: add `pit_summary` to the guarded done UPDATE (same transaction as `has_clv`), as `$n::jsonb` (build JSON with nlohmann; `NULL` when absent). Serve: in the summary handler add the object when the column is not NULL. Bump the schema version and pin.
- [ ] **Step 4: Run to verify pass.** Full `unit_tests.exe` (0 skipped; jobs-row delta 0).
- [ ] **Step 5: Commit** `feat(pit): backtest PIT summary stored with the job and served on /summary`. CHANGELOG entry (dated worklog style): what the PITs are, that they are raw pre-warp, the null cases, the 1.36/sqrt(n) rule.

---

### Task 2: Frontend — PIT histogram card and verdict

**Files:**
- Modify: `frontend/src/lib/types.ts` (`JobSummary.pit`), `frontend/src/lib/chartOptions.ts` (new `pitHistogramOptions`), `frontend/src/lib/components/Dashboard.svelte`, new `frontend/src/lib/components/PitCard.svelte`
- Modify: `frontend/scripts/smoke.mjs` (assert the field is present, `null` for the 3-customer sample), fixtures in existing tests
- Tests: `frontend/tests/chartOptions.test.ts` (or the existing chart options test file), new `frontend/tests/pit-card.test.ts`, `Dashboard` tests
- Docs: spec §4.1 note, `frontend/README.md` if it lists dashboard parts, `CHANGELOG.md`

**Interfaces:**
- Consumes: `JobSummary.pit: { bins: number[]; n: number; ks: number; ks_critical_5pct: number; calibrated: boolean } | null` (Task 1).
- Produces: `pitHistogramOptions(pit): EChartsOption` — 10 bars (x labels `0–0.1` … `0.9–1`), a horizontal mark line at `n / 10` labelled "Expected if calibrated".

- [ ] **Step 1: Failing tests.**
  - `pitHistogramOptions`: 10 categories, series data equals `bins`, mark line value is `n/10`, y axis name "Customers".
  - `PitCard`: with `pit === null` shows the one-line explanation ("Calibration check needs at least 26 weeks of earlier history and 100 customers, and the CLV range set to Automatic or Calibrated.") and no chart; with `n < 100` shows the chart but NO verdict sentence; with `calibrated === true` shows the verdict "Forecasts look well calibrated on your earlier history." plus the numbers (n, KS vs critical value); with `calibrated === false` shows "Forecasts are miscalibrated on your earlier history (KS 0.12 vs 0.04 allowed). The CLV range is corrected for this when set to Calibrated." only if the job's interval method is `conformal`, otherwise the same sentence without the correction clause (PitCard takes `intervalMethod` as a prop; Dashboard passes `job.interval_method` — read how Dashboard/JobView currently get job info and thread it through minimally); also a short "How to read this" line: a flat histogram means well calibrated; a U shape means intervals too narrow; a hump means too wide.
  - `Dashboard`: renders `PitCard` when `summary.pit !== undefined` (legacy API replies without the field render the same as `null`).
- [ ] **Step 2: Run to verify failure** (`npm test`).
- [ ] **Step 3: Implement** following the existing `Chart.svelte` / `chartOptions.ts` patterns and the uniform figure theme in use (colour tokens already defined for the other charts).
- [ ] **Step 4: Verify.** `npm test`, `npm run check` (0 errors), then the live smoke (api_server + worker + `npm run dev`, kill all afterwards). Additionally run ONE ad-hoc live check with a >= 300-customer, > 26-week synthetic CSV (generate with a short script; upload through the proxy at `http://127.0.0.1:5173/api/uploads?fit_mode=fast&interval_mode=auto` with `content-type: text/csv`, wait for done, GET `/api/jobs/{id}/summary`) and record the returned `pit` object plus a screenshot-free description of what the card shows (use the built-in browser pane or `get_page_text` to confirm the verdict text renders). Report the real numbers.
- [ ] **Step 5: Commit** `feat(frontend): PIT calibration card on the dashboard`. Update the spec §4.1 note (the PIT diagnostic is no longer deferred: it uses the conformal backtest PITs and is shown when the backtest ran) and CHANGELOG.

---

## Self-Review

- **Spec coverage:** replaces the "PIT/calibration diagnostic deferred" caveat (spec §4.1) with a working diagnostic; no new data requirements.
- **Placeholders:** none; "read how Dashboard gets job info" names the files; the schema-pin instructions name the test to read.
- **Type consistency:** `PitSummary{bins,n,ks,ks_critical_5pct}` ↔ API `pit{bins,n,ks,ks_critical_5pct,calibrated}` ↔ TS `JobSummary.pit` use identical names; `kPitBins=10`, `kMinPitSamples` used in C++ and mirrored as 100 in the UI text.
- **Known limitation to disclose in the final report:** the PITs describe the fast estimator fitted on the earlier window; for MCMC-fitted jobs they are an indicator of model-family calibration on the user's data, not of the exact MCMC fit.
