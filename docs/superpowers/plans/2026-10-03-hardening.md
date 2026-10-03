# Hardening Pass (audit findings + deferred minors) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove every defect found by the 2026-10-03 audit (`docs/superpowers/audits/2026-10-03-app-audit.md`, finding ids C1, I1-I9, M1-M9 below) plus the minors deferred from the interval-modes, worker-lanes and MCMC-hygiene reviews, so no known latent bug remains on this branch.

**Architecture:** Six themed tasks, ordered so later ones build on earlier ones: (1) storage/ingest/upload robustness, (2) job lifecycle (atomic claim, heartbeat + reaper, transactional batched result writes, lane config), (3) API hardening (paging, streaming export, network exposure, CSRF-style guards), (4) CLV semantics (`has_clv`, negative spend, summary wording) end to end including the frontend gating, (5) frontend fixes, (6) deferred test/perf/cleanliness items from earlier reviews. Each task is TDD, independently testable, and ends with a commit.

**Tech Stack:** C++17 (Drogon, Arrow, Catch2), Postgres, Redis, SvelteKit + Vitest, Docker compose.

**Spec:** `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md`. Findings reference: `docs/superpowers/audits/2026-10-03-app-audit.md` (each finding there has a concrete trigger scenario; the implementer must reproduce it in a failing test first wherever a test can express it).

## Global Constraints

- `db/schema.sql` is split on `;` by `ApplySchema` — no semicolon inside SQL comments. Schema changes must be idempotent (`ADD COLUMN IF NOT EXISTS`, `CREATE ... IF NOT EXISTS`).
- Windows build via `vcvars64.bat` (`C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat`), tree `cpp/build` (Ninja). Build `unit_tests api_server worker` before any live run; kill api_server/worker before relinking. Docker Desktop is running with Postgres/Redis up; DB/Redis tests must RUN, not skip. Wrap `std::min/max` in parentheses if Windows macros bite.
- Tests use `kTestJobQueueKey` / `kTestSlowJobQueueKey`, never production keys, and must dequeue what they push.
- Worker contract: `ProcessOneJob` never throws; MCMC and interval failures never fail a job; every customer still gets exactly one `forecast_results` row.
- Backward compatibility: existing API fields keep their names/types; new fields are additive. Existing tests may be changed only where the new behaviour intentionally differs, and each such change is named in the commit message.
- Frontend: `cd frontend && npm test` (add `-- --maxWorkers=2` if workers crash); `npm run check` stays at 0 errors.
- Do not change behaviour the audit listed under "Checked and found sound".
- Rulings already made (do not re-litigate): `PARETO_SLOW_WORKERS` is clamped to >= 1 (no way to disable the slow lane, which removes I2's footgun); the draws file is retained on MCMC success; negative `amount` values are accepted at ingest (refunds) but non-finite amounts are rejected; a customer whose mean spend is <= 0 gets `clv_unavailable`.

## Review Focus

1. Every audit finding listed under a task has a test that fails before the fix (or an explicit justification in the report if it cannot be expressed as a test, e.g. compose port binding).
2. No regression in the normal path: the smoke script (`node frontend/scripts/smoke.mjs`, needs api_server + worker + the frontend dev server) passes at the end of Tasks 2, 3 and 5.
3. Atomicity: a job is never processed twice, never left `running` after a worker death (within the lease), and a partially written result set never survives a failed job.
4. Security: nothing listens beyond loopback by default; Postgres/Redis credentials come from the environment with the current dev values as defaults only.

---

### Task 1: Storage, ingest and upload robustness (I4, I9, M4, M5, M9, I3-ingest, storage minors)

**Files:** `cpp/src/storage.cpp`, `cpp/include/pareto_nbd/storage.hpp`, `cpp/src/api_routes.cpp` (upload handler), `cpp/src/api_main.cpp`, `cpp/src/worker_main.cpp`, `cpp/src/ingest.cpp`, `cpp/src/subprocess.cpp`, `cpp/src/mcmc_fit.cpp`; tests in `cpp/tests/test_storage.cpp`, `test_uploads_endpoint.cpp`, `test_ingest.cpp`, `test_subprocess.cpp`, `test_mcmc_fit.cpp`.

- [ ] **Step 1: Failing tests, one per item.**
  - **Storage key validation (centralised):** one internal validator used by `Put`, `Exists`, `GetPath`, `Remove` rejects empty keys, absolute keys, any `..` component, and keys resolving to a directory for `Remove`; `Put`/`GetPath` throw `std::invalid_argument`, `Exists` returns false, `Remove` is a no-op for invalid keys. Tests: `Put("../x")`, `Put("/abs")`, `Put("")` throw; `Remove("")` and `Remove("mcmc")` (an existing dir) leave the dir/root intact.
  - **I9:** `Put` writes to a temp name in the same directory then renames; it checks stream state after flush/close and throws `std::runtime_error` on failure. Test with an unwritable target (key under a path component that is an existing regular file) -> throws, no partial target file remains.
  - **I4:** `POST /uploads` with an invalid CSV (e.g. `a,b\n1,2\n`) returns 400 and leaves no file under the storage root (list `uploads/`); the same for any other rejection path after `Put` and before the job row insert. On the 503 enqueue-failure path the job row exists and references the file, so the file is kept. Use a small RAII guard disarmed after the job row insert.
  - **M4:** both binaries read `PARETO_UPLOAD_DIR` (default `./data/uploads` for dev), convert to an absolute path, create it if missing, and exit 1 with a clear message if it is not a writable directory. Put the shared logic in one function (e.g. `ResolveUploadDir()` in `storage.hpp/.cpp`) and unit-test it (default, env override, unwritable -> throws).
  - **M5:** `ingest_csv` on a CSV with `1969-12-31T12:00:00` and `1970-01-01T00:00:00` purchases for one customer yields two distinct days (floor division).
  - **I3-ingest:** a CSV with an `inf`/`nan`/`1e309` amount makes `ingest_csv` throw `IngestError` with a user-facing message naming the problem and the row; negative amounts are accepted.
  - **M9:** `RunWithTimeout` computes the Windows wait in 64-bit and clamps below `INFINITE`; `RunMcmcFit` caps `PARETO_MCMC_TIMEOUT_S` to 86400. Test via a small exported helper (e.g. `ClampTimeoutMs(int seconds)` returning `uint32_t` on all platforms) with inputs 0, 600, 4294968, 5000000, `INT_MAX`.
- [ ] **Step 2: Run to verify failure.** Build `unit_tests`; expected compile errors and failing assertions.
- [ ] **Step 3: Implement** each item as specified above. Keep the validator private to `storage.cpp`.
- [ ] **Step 4: Run to verify pass.** Full `unit_tests.exe`; `api_server`/`worker` build.
- [ ] **Step 5: Commit** `fix(storage,ingest,upload): validate keys, atomic writes, no orphan uploads, shared upload dir, floor-day, finite amounts, safe timeout`.

---

### Task 2: Job lifecycle, atomic claim, heartbeat/reaper, transactional writes, lane config (C1, I1, I2, I8, M1, lane minors)

**Files:** `db/schema.sql`, `cpp/src/worker.cpp`, `cpp/include/pareto_nbd/worker.hpp`, `cpp/src/worker_main.cpp`, `cpp/src/api_routes.cpp` (refit + job JSON), `cpp/src/queue.cpp` only if needed; tests in `cpp/tests/test_worker.cpp`, `test_refit_endpoint.cpp`, `test_jobs_endpoint.cpp`, `test_uploads_endpoint.cpp`.

- [ ] **Step 1: Failing tests.**
  - **I1:** `ProcessOneJob` on a job whose status is not `queued` (`failed`, `done`, `running`) returns without touching it (status, `completed_at`, results unchanged). The claim is `UPDATE jobs SET status='running', started_at=now(), heartbeat_at=now() WHERE id=$1::uuid AND status='queued' RETURNING upload_path, fit_mode, interval_mode` (new columns `started_at`, `heartbeat_at` TIMESTAMPTZ, idempotent). A job id pushed twice results in exactly one processing run (two sequential `ProcessOneJob` calls: the second is a no-op).
  - **C1:** (a) a heartbeat: while a job is processing, `heartbeat_at` is refreshed at least every `kHeartbeatSeconds` (30, overridable for tests via env `PARETO_HEARTBEAT_S`); implement with a small RAII heartbeat thread inside `ProcessOneJob` using the shared DB client, joined on every exit path before the final status update. (b) `ReapStaleJobs(db, lease_seconds)` marks jobs with `status='running' AND heartbeat_at < now() - lease` as `failed` with `error_reason='worker interrupted, please resubmit'` and `completed_at=now()`, deletes their partial `forecast_results`, and returns the count. Tests: a job inserted as running with an old heartbeat is reaped; one with a fresh heartbeat is untouched; a done job is untouched; a running job with NULL `heartbeat_at` is judged by `started_at`. (c) `worker_main` runs a reaper thread every 30 s with lease 120 s (env `PARETO_JOB_LEASE_S`) and once at startup. Assert in a test that the defaults satisfy `lease >= 3 * heartbeat`.
  - **I8:** `ScoreCohortAndWriteResults` runs inside one transaction (`db->newTransaction()`), bulk-upserts customers per chunk of 5000 (`INSERT ... SELECT unnest($1::text[]) ... ON CONFLICT ... DO UPDATE SET external_customer_id = EXCLUDED.external_customer_id RETURNING external_customer_id, id`) and inserts results per chunk with `unnest` arrays, keeping the per-customer `data_quality`/CLV/interval logic and the `ON CONFLICT (job_id, customer_id) DO NOTHING` semantics. Tests: results identical to the existing per-row path for the existing test cohorts (existing worker/integration tests keep passing); a forced mid-write failure (inject via a test hook or a value that makes the second chunk fail) leaves ZERO `forecast_results` rows for that job; a cohort larger than one chunk (e.g. 12,000 customers generated in the test) writes 12,000 rows with the right counts.
  - **I2:** `worker_main` clamps `PARETO_SLOW_WORKERS` and `PARETO_FAST_WORKERS` to [1, 16]; extract the parsing into a testable `ParseLaneCounts` and test the clamps (`0` -> 1, `-3` -> 1, `99` -> 16, junk -> default). Fix the stale comment that says `0` disables MCMC.
  - **M1:** partial unique index `CREATE UNIQUE INDEX IF NOT EXISTS jobs_one_pending_refit ON jobs(source_job_id) WHERE source_job_id IS NOT NULL AND status IN ('queued','running')`; the refit handler catches the unique violation and returns the same 409 as the SELECT check. Store `n_customers INTEGER` on the job at upload time (idempotent column; set by `/uploads` from the validation parse); the refit handler returns 409 `{"error":"this cohort is too large for the high-precision fit"}` when `n_customers > kMcmcMaxCustomers`; `GET /jobs/{id}` adds `n_customers` and `can_refit` (bool: done, not already mcmc, within size limit, no pending refit). Tests for each branch.
  - **Lane minors:** log lines from lane threads are serialised by a process-wide mutex (single `LogLine(std::string)` helper); a wiring test for the lane thread assignment: extract `StartLanes(...)` returning the thread handles, or test that a job pushed on each test queue is processed by loops started the way `worker_main` starts them.
- [ ] **Step 2: Run to verify failure.** Expected: missing symbols/columns and failing assertions.
- [ ] **Step 3: Implement.** Keep `ProcessOneJob`'s never-throws contract. The reaper must not reap a job younger than the lease measured from `started_at`.
- [ ] **Step 4: Run to verify pass.** Full `unit_tests.exe`; then a live check: start worker + api_server, upload a CSV, kill the worker mid-job with a sleeping fake MCMC CLI (`PARETO_MCMC_CLI` pointing at `cpp/tests/fixtures/lane_sleepy_mcmc_cli.py`, short `PARETO_JOB_LEASE_S=10`, `PARETO_HEARTBEAT_S=2`), restart the worker, and confirm the job becomes `failed` ("worker interrupted") within the lease and a new refit is allowed. Run the smoke script. Kill all processes afterwards.
- [ ] **Step 5: Commit** `fix(worker): atomic job claim, heartbeat and reaper, transactional batched writes, lane config, refit race`. Add the CHANGELOG entry.

---

### Task 3: API hardening (I5, I7, M2, M3 and the API minors)

**Files:** `cpp/src/api_routes.cpp`, `cpp/include/pareto_nbd/db.hpp`, `cpp/include/pareto_nbd/queue.hpp`, `cpp/src/api_main.cpp`, `docker-compose.yml`, `frontend/src/lib/server/*` (proxy header), `frontend/src/lib/api.ts`; tests in `cpp/tests/test_results_endpoint.cpp`, `test_export_endpoint.cpp`, `test_uploads_endpoint.cpp`, `test_refit_endpoint.cpp`, `test_jobs_endpoint.cpp`, `test_db.cpp`/`test_queue.cpp`.

- [ ] **Step 1: Failing tests.**
  - **I5:** `/jobs/{id}/results`: `page_size` clamps to [1, 500] (a request for 100000 returns at most 500 rows and the response reports the clamped `page_size`); `page` clamps to >= 1 and to an upper bound such that `(page-1)*page_size` fits `int64` and is bound as `bigint`; non-numeric or negative `page`/`page_size` -> 400 `{"error": "page and page_size must be positive integers"}` (previously a silent default — check the existing tests and update only where they relied on the silent default, naming them in the commit). `page=3&page_size=1500000000` -> clamped, 200, no 500.
  - **M2:** `/jobs/{id}/export.csv` streams in keyset pages of 10,000 rows so no full `Result`/string is built; the output bytes for the existing export tests are unchanged (header row, quoting, formula-injection prefix). Add a test with > 10,000 customers (generated with SQL `generate_series` inserts) asserting row count, first/last row and that the ordering is stable with no duplicates across page boundaries. If Drogon's stream API cannot be used cleanly, a chunked async stream response with a writer loop is acceptable; report what was chosen.
  - **M3:** the upload handler writes directly from the request body view without an extra full `std::string` copy (`UploadStorage::Put` taking `std::string_view`), and a concurrency cap (atomic counter guard class, default 4 simultaneous upload validations, env `PARETO_MAX_CONCURRENT_UPLOADS`) returns 429 `{"error":"too many uploads in progress, retry shortly"}` beyond it. Unit-test the guard class (acquire/release/limit).
  - **I7:** (a) `docker-compose.yml` publishes Postgres and Redis on `127.0.0.1:` only; (b) Postgres DSN, Redis URI and the API listen address/port come from env (`PARETO_DB_CONN`, `PARETO_REDIS_URI`, `PARETO_API_HOST` default `127.0.0.1`, `PARETO_API_PORT` default 8080) with the current dev values as defaults, via small helper functions with unit tests (default and override); the frontend dev proxy target keeps working with the loopback default; (c) `POST /uploads` requires `Content-Type: text/csv` (415 otherwise) — the frontend already sends it and a cross-origin page cannot send it without a CORS preflight; `POST /jobs/{id}/refit` requires header `X-Pareto-Client: ui`, which the frontend proxy and `api.ts` add on every request; missing -> 403. Update the existing tests and the smoke script to send the header/content type, naming them in the commit message. Document in the CHANGELOG that Redis `requirepass` should be set for any non-loopback deployment (do not add auth to the dev compose).
  - **API minors:** re-wrap the over-long SQL string lines and fix the refit lambda indentation in `api_routes.cpp`; add the missing slow-lane 503 test (enqueue failure on the slow lane marks the job failed and returns 503 — read the existing fast-lane 503 test and mirror it); the refit rejects-unfinished test also asserts the message; add `.gitignore` entries for `data/uploads/`, `data/test_*uploads*/` and `cpp/data/`.
- [ ] **Step 2: Run to verify failure.**
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run to verify pass.** Full `unit_tests.exe`, `npm test`, and the smoke script with api_server + worker + dev server (loopback defaults) — all pass. Kill processes.
- [ ] **Step 5: Commit** `fix(api): bounded paging, streamed export, loopback-only defaults, env config, csrf-style guards, upload cap`.

---

### Task 4: CLV semantics end to end (I3-worker, I6, M7)

**Files:** `db/schema.sql`, `cpp/src/worker.cpp`, `cpp/src/api_routes.cpp` (job JSON, summary), `frontend/src/lib/types.ts`, `frontend/src/lib/components/Dashboard.svelte`, `SummaryTiles.svelte`, `CustomerTable.svelte`; tests in `cpp/tests/test_worker.cpp`, `test_summary_endpoint.cpp`, `test_jobs_endpoint.cpp`, `frontend/tests/*`.

- [ ] **Step 1: Failing tests.**
  - **I3-worker:** a cohort where a repeat customer has `m_bar <= 0` (refund-heavy) gets `data_quality='clv_unavailable'` with 0.0 CLV placeholders (unless the more specific `insufficient_history`/`forecast_unavailable` applies), never a negative CLV flagged `ok`; the Gamma-Gamma fit still excludes `m_bar <= 0` customers. Test with the audit's scenario (customer A: 50, -80, 10) plus an all-positive control customer.
  - **I6:** persist `jobs.has_clv BOOLEAN` (idempotent column) set by the worker (true only when Gamma-Gamma was fitted AND the cohort has an amount column); `GET /jobs/{id}` and `GET /jobs/{id}/summary` expose `has_clv`; for jobs without CLV, rows keep `clv_*` = 0.0 and quality unchanged, but `summary.total_clv` and the CLV histogram are `null` (document the exact shape in the report; CLV jobs keep their current field names). Frontend: when `has_clv` is false, hide the "Total CLV" tile, the CLV histogram and the CLV/CLV-range columns, and show a one-line explanation ("No spend data in this upload, so no lifetime-value figures"). Update `types.ts` and fixtures; Vitest cases for both states. Legacy rows (`has_clv` NULL) are treated by the API as `quality_counts.ok > 0` like today (state this explicitly in code).
  - **M7:** label the tile "Total CLV (repeat customers)" and make the exclusion caption per statistic and accurate (what is excluded from each number); Vitest asserts the label text and caption.
- [ ] **Step 2-4:** run, implement, verify (`unit_tests.exe`, `npm test`, `npm run check`).
- [ ] **Step 5: Commit** `fix(clv): flag non-positive spend, job-level has_clv, accurate summary labels`.

---

### Task 5: Frontend fixes (M6, M8, poller deadline, UI gating tests, smoke compatibility)

**Files:** `frontend/src/lib/components/JobView.svelte`, `frontend/src/lib/poller.ts`, `frontend/package.json`, `frontend/scripts/smoke.mjs`, `frontend/README.md`; tests in `frontend/tests/`.

- [ ] **Step 1: Failing tests.** **M6:** after a connection error screen, clicking Retry restarts polling (a retry counter in `$state` read by the polling `$effect`; test with the existing poller/JobView harness: the first N fetches fail, then succeed after the click -> the job renders). **Poller deadline (C1 UI half):** `pollJob` stops after a configurable overall deadline (default 30 min) with a clear "taking longer than expected" state and a manual "Check again" button (fake timers). **UI selector gating:** `+page.svelte` shows the CLV-range selector only when the CSV has an `amount` column and sends `'none'` otherwise (extend any existing test, don't duplicate). **M8:** `package.json` start script uses `cross-env` (devDependency, lockfile updated via npm) with `BODY_SIZE_LIMIT=100M`; `frontend/README.md` documents `API_BASE_URL` and `BODY_SIZE_LIMIT`. **Smoke:** `smoke.mjs` replaces `URLSearchParams.size` with `[...params].length` (or equivalent) so it runs on Node 18+.
- [ ] **Step 2-4:** run (RED/GREEN), `npm test`, `npm run check`, smoke script live.
- [ ] **Step 5: Commit** `fix(frontend): working retry, polling deadline, cross-platform start script, gating tests`.

---

### Task 6: Deferred review items (interval engine, worker perf, test hygiene)

**Files:** `cpp/src/predictive.cpp`, `cpp/src/interval.cpp`, `cpp/include/pareto_nbd/interval.hpp`, `cpp/src/worker.cpp`, `cpp/src/ingest.cpp`, `cpp/src/mcmc_fit.cpp`, tests across `cpp/tests/`.

- [ ] **Step 1: Failing tests / items.**
  - **Simulator guards:** `SimulatePredictiveCounts` returns all zeros when `x`, `T`, `horizon` or `p_alive_value` is non-finite or `alpha+T`/`beta+T`/`s`/`r+x` is not > 0 (never reaches `std::gamma_distribution` UB); Poisson draws use `std::poisson_distribution<int64_t>` and a non-finite mean yields 0. Tests for each guard; tighten the mean test tolerance to 2% (200,000 draws, seeded) and add a spread check: the 95th percentile of the draws lies within a band computed from a larger reference simulation with a different seed.
  - **ONNX once:** `fit_amortized` builds the `AmortizedModel` once per job (shared via `std::shared_ptr` captured by the lambda) instead of per call; verify by a counter hook or report timing.
  - **p_alive once:** `ComputeCountIntervals` accepts optional precomputed per-customer P(alive) for the final cohort (`const std::vector<double>*`), and the worker computes P(alive) once and passes it to both scoring and intervals; the backtest still computes its own. Existing tests still pass; add one asserting identical intervals with and without the precomputed vector.
  - **Interval tests:** the `pits.size() < kMinCalibrationCustomers` path (a fitter whose parameters make `p_alive` overflow for most calibration customers, or a small test seam), explicit `parametric` through the worker (method `parametric`, NULL note), `none` on an amount-less CSV, the Gamma-Gamma-failure note path through the worker (a cohort with amounts but every repeat customer amount 0), and a malformed/empty `as_of_date` into `ComputeCountIntervals` falls back with an accurate note (not the history-length message).
  - **ingest:** `ShiftIsoDate`/`ParseIsoDateToDays` reject impossible dates like `2024-02-30` with `IngestError` (round-trip check after `timegm`).
  - **MCMC:** cleanup test for the "sampler returned invalid parameters" path; after a timeout kill on Windows the draws file is removed with a bounded retry (3 tries, 100 ms apart) because the killed child may still hold the handle.
  - **Test hygiene:** temp CSVs in `test_ingest.cpp` and `test_interval.cpp` are cleaned by an RAII helper even when a `REQUIRE` fails; `<cstdio>` is included where `std::remove` is used.
  - **Docs:** note in the CHANGELOG that existing job rows predate `interval_mode` and default to `auto`, so a refit of a legacy job now produces an interval.
- [ ] **Step 2-4:** run, implement, verify (full `unit_tests.exe`).
- [ ] **Step 5: Commit** `fix(interval,worker): input guards, single model load, single p_alive pass, missing tests and cleanup`.

---

## Self-Review

- **Audit coverage:** C1 (Task 2 + Task 5 poller), I1 (T2), I2 (T2), I3 (T1 ingest, T4 worker), I4 (T1), I5 (T3), I6 (T4), I7 (T3), I8 (T2), I9 (T1), M1 (T2), M2 (T3), M3 (T3), M4 (T1), M5 (T1), M6 (T5), M7 (T4), M8 (T5), M9 (T1). Deferred minors: simulator guards, ONNX once, p_alive once, interval tests, ingest date validation, mcmc cleanup tests, storage key validator, temp-file RAII, lane logging/wiring, API formatting and slow-lane 503 test, `.gitignore`, legacy-row doc (T1, T2, T3, T6).
- **Placeholders:** none intentionally; where a task says "read that test and mirror it" the file is named.
- **Cross-task interfaces:** Task 2 adds `jobs.n_customers`, `started_at`, `heartbeat_at`; Task 4 adds `jobs.has_clv`; Task 3 touches the same job JSON as Tasks 2 and 4 (additive fields only: `n_customers`, `can_refit`, `has_clv`) — later tasks must preserve earlier additions. Task 3's required headers/content type are consumed by Task 5's frontend and smoke changes (Task 3 owns the proxy header; Task 5 must not remove it).
- **Known residual (not in scope):** no multi-tenant auth (by design), no retention sweep for old uploads/draws (explicit follow-up).
