# Changelog

All notable changes to this project are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

<!-- Dated development log: a running record of what was done each session (newest first),
     alongside the usual Keep-a-Changelog release notes grouped within each day. -->

### 2026-12-24 — UI redesign

- **Workspace.** Dark theme; past forecasts in a sidebar; each forecast has the tabs What to do,
  Overview, Customers and Model health. The upload form's technical settings moved into "Advanced
  options". "P(alive)" reads "Still active" and "CLV" reads "Value".
- **API.** Forecast names (`jobs.name`, schema version 7), `GET /jobs`, and a "slipping away"
  segment (`summary.slipping`, `results?segment=slipping`): repeat customers in the top quarter by
  value with P(alive) below 0.5.
- **Packaging.** `build_dist.ps1 -Build <dir>` packages from any build folder.

### 2026-10-04 — Customer-ready Windows package, first-run tutorial, sample dataset

- **One-click package.** `packaging/build_dist.ps1` assembles `ParetoNBD/` (and a zip, 206 MB, 616 MB
  unpacked): `ParetoNBD.exe`, the C++ service, portable PostgreSQL 16 and Redis 5 for Windows, Node, an
  embedded Python 3.13 with numpy/scipy/pandas (so the high-precision refit works), the ONNX model, the UI
  and the CDNOW sample. Nothing else has to be installed on the customer's PC; the Visual C++ runtime ships
  app-local.
- **`ParetoNBD.exe`** (`cpp/launcher/launcher.cpp`, static CRT, pure Win32): creates its own database on
  first run, picks free ports on 127.0.0.1, starts postgres, redis, api_server, worker and the web UI in
  order, waits for each, opens the browser, and stops everything when its window is closed. Data lives in
  `%LOCALAPPDATA%\ParetoNBD`. Children run in a job object, so even a killed launcher leaves nothing
  running. One instance per data folder; a second launch opens the running one.
- **Relocatable service.** `PARETO_MODELS_DIR` overrides the compile-time models directory (the other paths
  were already configurable).
- **First-run tutorial.** A five-step dialog shows on first load (what the tool does, the file format,
  options, reading the results, try the sample). "Don't show this again" is remembered in localStorage;
  the Help button reopens it. A bug found by driving the real UI: the tutorial's sample button did nothing
  when the upload page was already open (navigating to the same route does not re-run on-mount code); it
  now asks the page directly.
- **Sample data.** "Try the sample data" loads the bundled CDNOW sample (6,919 purchases, 2,357 customers,
  78 weeks) as if it were picked: 1.1 s to forecast, with a calibrated CLV range and a calibration check;
  the MCMC refit gives r 0.57, alpha 12.6, s 0.42, beta 11.1 (published Pareto/NBD fits are r 0.55,
  alpha 10.6).
- **Tested in the unzipped package, with Docker's containers stopped:** the full smoke script (including a
  real MCMC refit with the bundled Python), a headless-Edge run of the whole customer flow with
  screenshots, a restart after a hard kill (4 s, data intact), a clean stop (PostgreSQL "server stopped",
  no processes left). The smoke script now accepts 403 as well as 415 for a text/plain upload: the
  production web server's own cross-site check answers first.
- **Not done / known:** the package is unsigned (Windows SmartScreen will warn), has not been run on a
  machine without Visual Studio, and the CDNOW file carries no redistribution terms (see
  `THIRD-PARTY-NOTICES.txt`).

### 2026-10-04 — C++ SaaS app: model-parameter posterior, and fixes from a code review of the retention work

**New: the MCMC posterior is used.** Until now the saved draws were written and never read.
- `src/mcmc_cli.py` also writes a posterior summary of r, alpha, s and beta (mean, sd, 5% and 95% quantiles).
- The worker stores it in `jobs.param_summary` in the done-flip statement (schema version 6). An amortized
  fit has no posterior, so it stores NULL.
- `GET /jobs/{id}/summary` serves it as `params` (null for an amortized fit, an older job, or a stored value
  of the wrong shape: `PosteriorSummaryOrNull` validates it).
- The dashboard shows a "Model parameters" card for MCMC jobs: the four parameters with 90% ranges, and the
  typical purchase rate (r / alpha per week) and mean lifetime (beta / (s - 1) weeks, only when s > 1).

**Fixed (review findings, all in the new retention code).**
- **Files outliving a deleted job.** `DeleteJobData` committed the row deletion and then removed the files,
  so a file that could not be removed (a Windows reader) was left behind for good with no row to find it by.
  The files are now removed inside the transaction, before the commit; a problem rolls the whole deletion
  back and the job is still there to retry. A failed attempt (file problem or deadlock) is tried twice more.
- **Deadlock risk.** The deletion locked `forecast_results` before `customers`, the reverse of the worker's
  order. It now locks the job, then the customers it first saw (in id order), then the results.
- **Sweep blocking the reaper.** The retention sweep shares the reaper thread with the lease and requeue
  sweeps. It now stops starting new jobs after 30 s or when the worker is stopping.
- **A stuck job starving the batch.** The due-files query ordered by id, so 500 jobs with unremovable files
  would take every sweep's whole batch. Jobs are now taken most overdue first, and a job whose files cannot
  be removed is pushed back an hour.
- **Shared upload leaked.** A source job and its refit released at the same moment could each see the other as
  still holding the shared upload and neither removed it. `files_deleted_at` is now set before the files are
  removed, so the last one to look sees the other as released.
- **Refit racing a release.** The refit INSERT now also requires `files_deleted_at IS NULL` (409 otherwise).
- **IO thread.** `DELETE /jobs/{id}` ran on the connection's IO thread; it now runs on its own thread and
  answers 500 with a retry message if nothing could be deleted.
- **Upload page ignored the server's default.** It always sent `retention_days=30`. The new default choice,
  "standard period", sends nothing, so an operator's `PARETO_UPLOAD_RETENTION_DAYS` applies.
- Not changed: the reported `VCPKG_PROVIDED_FORTRAN` in the overlay triplet is a verbatim copy of the stock
  triplet's line, not an addition.
- Tests: 298 cases / 18,840 assertions pass (5 new retention tests, 2 posterior validators, worker and
  summary coverage), 143 frontend tests, live smoke passes. A deadlock found on the way: the delete
  transaction holds the pool's only connection, so the shared-upload check inside it must use the
  transaction (it does).

### 2026-10-04 — C++ SaaS app: overlay triplet removes the ONNX "Schema error" noise

- **Cause.** The vcpkg `onnxruntime` port requires the `onnx` port to be built with
  `ONNX_DISABLE_STATIC_REGISTRATION=ON` (its portfile warns about it), but the stock `onnx` port does not
  set it. onnx therefore registered its operator schemas at load time and onnxruntime registered them again
  when a model loaded: about 611 `Schema error: Trying to register schema ... already registered` lines on
  stderr per full test run, and a Debug-only assertion.
- **Fix.** Overlay triplets `cpp/triplets/x64-windows.cmake` and `x64-linux.cmake` are copies of the stock
  triplets plus `-DONNX_DISABLE_STATIC_REGISTRATION=ON` for the `onnx` port. `cpp/CMakePresets.json` sets
  `VCPKG_OVERLAY_TRIPLETS`, so the `default` preset picks them up from a fresh clone.
- **Cost.** A triplet file is part of every port's ABI hash, so the first configure rebuilt all 98 ports
  (about 1.5 hours here, and it needs roughly 30 GB of scratch space in `vcpkg/buildtrees` unless
  `-DVCPKG_INSTALL_OPTIONS=--clean-buildtrees-after-build` is passed). Later configures reuse the install.
- **Verified.** `[amortized_model]` prints 0 Schema error lines (was 611 in a full run); the full suite is
  identical (290 cases, 18,776 assertions, 0 skipped, jobs-row delta 0); api_server and worker start and the
  live smoke script passes.
- **Debug builds.** A Debug build with the overlay (configured through `cmake --preset default`, so that
  command is verified) passes the full suite: 290 cases, 18,776 assertions, 0 Schema errors. The Debug-only
  abort the old comment in `cpp/CMakeLists.txt` described is gone; Release stays the default build type
  because an unset type under Ninja means no optimisation.

### 2026-10-04 — C++ SaaS app: data retention and deletion (backend)

- **Per-job choice at upload.** `POST /uploads?retention=keep|delete&retention_days=N`. `keep` (default)
  stores the file for N days (default `PARETO_UPLOAD_RETENTION_DAYS`, capped by
  `PARETO_UPLOAD_RETENTION_MAX_DAYS`); `delete` removes the upload, MCMC intermediates and draws as soon as
  the forecast is done (no refit afterwards). Bad values answer 400.
- **Enforcement.** The worker sets `files_expire_at` in the same statement that flips the job to done, or
  deletes the files at once in `delete` mode. A sweep in the reaper loop (`PARETO_RETENTION_SWEEP_S`)
  deletes expired files and, only if `PARETO_RESULTS_RETENTION_DAYS` > 0, purges whole old jobs. Batches
  of 500, idempotent, never throws; a failed file removal is retried by the next sweep.
- **`DELETE /jobs/{id}`** (needs `X-Pareto-Client: ui`): 403 / 400 / 404 / 409 while queued or running /
  200. One transaction under a row lock, so a worker cannot claim the job mid-delete. Customers another
  job's results still reference are handed over, never deleted; refits of the deleted job keep their rows
  with `source_job_id` cleared.
- **`GET /jobs/{id}`** gains `retention_mode`, `retention_days`, `files_expire_at`, `files_deleted_at`;
  `can_refit` is false once the files are gone. Legacy rows behave as `keep` with no expiry.
- Schema bumped (see `kSchemaVersion`); full suite 290 cases / 18,776 assertions pass.

### 2026-10-04 — C++ SaaS app: stable export for any job size (revised after review)

**Schema version 4 (second review).**
- The schema file changed after the interim v3 of 2ca0415, and a database that applied that v3 would
  never re-apply it, so the final shape is schema version 4.
- `kMinWorkerSchemaVersion` stays 3: v4 adds only a function and an index that workers never use, so
  v3-built workers remain compatible.
- New partial index `forecast_results_missing_export_key_idx (job_id, customer_id) WHERE
  external_customer_id IS NULL`:
  - It is empty once every row has its key (16 KB on the dev table).
  - The backfill's start-up check and the export's per-job probe are each an Index Only Scan of it: one
    buffer, about 0.1 ms.
  - The backfill visits only the rows it has to fill.
- Export responses carry a `date` header again.
- Pipelined requests ahead of an export cannot be detected per request: Drogon keeps that state in its
  internal `HttpRequestParser`. This remains a documented limitation.

**Problem (measured first).** The test job: 100,000 customers in the dev database, 425,000 result rows in all.
- **Per-page cost.** `EXPLAIN (ANALYZE, BUFFERS)` of the export's page query showed the same plan for every
  page: two parallel sequential scans (`forecast_results` and `customers`), a hash join and an on-disk sort.
  The first, middle and last pages took 102.7, 66.3 and 46.3 ms, about 20,000 buffers each. Page cost
  followed the size of the whole table, not the page.
- **IO-thread starvation.** Drogon's pull stream runs the page fetch on the connection's IO thread, and
  trantor keeps calling it until the socket is full. With a fast client, the export held its IO thread for
  the whole download: a request landing on that thread waited 1.1 s behind a 1.3-1.7 s export.
- **Silent short files.** A purge of the job's rows mid-export ended the download as a complete-looking
  short file.

**Index-backed keyset (schema version 3).**
- `forecast_results.external_customer_id` is a copy of the customer's external id. The worker writes it in
  the statement that upserts the customer.
- `forecast_results_export_idx (job_id, external_customer_id, customer_id)` serves the page order.
- A page is one call of the SQL function `pareto_export_page`. It is a plain statement, not a transaction:
  Drogon's pool hands a free connection to a waiting transaction before any waiting plain query. An
  intermediate version ran each page in its own transaction, and a probe then waited 3.8 s behind an
  export on the single-connection test pool.
- The function's `SET enable_sort = off` leaves the ordered range scan of the index as the only plan,
  whatever the statistics say. Without it, the planner chose a bitmap scan plus a sort of all the job's
  remaining rows for a job that had not been analyzed yet.
- After: 9.5, 5.0 and 8.3 ms per page in psql. In the test, 487-763 buffers per page as called, and 10,000
  rows touched per page. CSV row order and bytes are identical (same SHA-256 before and after).

**Two-phase migration.**
- Applying v3 is metadata-only: it adds the nullable column, the index, the function, and
  `schema_version.min_worker_version`. It rewrites no row (a test checks that `xmin` and `ctid` stay the
  same).
- Rows from before v3 are filled by `BackfillExportKeys`. api_server runs it on a background thread once
  the listener is up. It works in batches of 5,000 over the `(job_id, customer_id)` index: short
  autocommit statements with 50 ms pauses. It is idempotent, resumable through its cursor, and logs its
  progress.
- Until a job has no NULL key left, its export uses the older join-based page query. The output is
  byte-identical. The choice is made once, when the export starts.
- Measured times:

  | Step | 325,000 rows (dev) | 2,000,000 rows (scratch database) |
  |---|---|---|
  | Index build | 0.6 s | 2.5 s |
  | ADD COLUMN | 1 ms | 1 ms |
  | Backfill | — | 106 s (about 19,000 rows/s) |

- **Very large tables.** Create the index by hand with `CREATE INDEX CONCURRENTLY` before upgrading. The
  schema apply then finds it already there.

**Storage and write cost.**
- For 1,000,000 rows, the column and index add 118 MB: 328 MB becomes 446 MB (heap +12 MB, index 106 MB).
- A worker-style insert of 100,000 rows in 5,000-row statements takes about 17% longer: 3.0 s becomes 3.5 s.

**Mixed-version safety.**
- api_server raises `schema_version.min_worker_version` to `kMinWorkerSchemaVersion` (3), in the same
  transaction as the version row. It never lowers it.
- A worker requires `db.version >= its version >= db.min_worker_version` at startup. It checks again before
  claiming jobs, with the result cached for 30 s. While incompatible, it claims nothing and logs the reason
  at every check, so jobs stay queued instead of failing.
- **v2 binaries predate this guard.** For the v2 to v3 upgrade, the order is: stop all workers, start the
  new api_server (it migrates), then start the new workers.

**No IO-thread starvation, HTTP/1.1 and HTTP/1.0.** Every export (`CsvExport`) works the same way:
- It looks up the job status and checks for missing keys asynchronously, counts the rows asynchronously,
  and fetches every page asynchronously.
- Pages are formatted on the database client's thread. The IO thread only copies bytes.
- The response head goes out as a Drogon pass-through response. The body follows on a raw trantor async
  stream on the same connection: chunk-framed for HTTP/1.1, raw for HTTP/1.0.
- Back-pressure is 1 MiB, polled every 10 ms.
- Results:
  - Whole 100,000-row export: 0.39-0.44 s (was 1.7 s).
  - Concurrent probes: worst 33 ms (was 1.1 s).
  - With every page query slowed to 300 ms (test hook): probes worst about 0.4 s over HTTP/1.1 and 1.0.
  - 12 concurrent 20,000-row exports: done in 1.1 s, worst probe 0.6 s.
  - A 300 KB/s client: +4 MB peak working set.
- Drogon's own stream responses cannot do this. The pull stream monopolises the IO thread. The async
  stream always appends the terminating chunk, and Drogon refuses it for HTTP/1.0.

**Completeness check.**
- The job's rows are counted when the export starts. The export ends as complete only if exactly that many
  rows were sent.
- Otherwise it fails visibly: the chunked body ends without its terminating chunk (HTTP/1.1), or with the
  `#ERROR` line (HTTP/1.0), and the connection is shut down.
- A failure before the first page is still a 500, and an unknown or unfinished job a 404.
- Export responses carry `content-type`, `connection`, `date` and (HTTP/1.1) `transfer-encoding`,
  but no `server` header.

**Tests.**
- 100,000-row job, not analyzed: the function body touches at most 1.5 x page size rows per page. The call
  as sent uses at most 2,000 buffers. The last page costs at most 3 x the first.
- Byte-correct exports over HTTP/1.1 and HTTP/1.0 with a 300 ms page delay, while probes stay under 1 s.
  Before the fix, the probes stalled for the whole export.
- A purge mid-export fails visibly over HTTP/1.1 and HTTP/1.0.
- Other jobs' churn changes nothing.
- Legacy rows use the join path with identical bytes. The backfill works in partial batches, then resumes,
  is idempotent (same `xmin`), and switches the job to the index path.
- The worker gate and loop leave a job queued while incompatible. Compatibility branches are covered, and
  `min_worker_version` is never lowered.
- A load test runs 12 concurrent exports.

### 2026-10-04 — C++ SaaS app: locale-independent lock-timeout detection
- **Problem.** `ApplySchemaWithRetry` decided whether to retry by finding "lock timeout" in the error text.
  A server with a non-English `lc_messages` writes, for example, "storniere Anfrage wegen Zeitüberschreitung
  einer Sperre", so a busy table made `api_server` give up at once instead of retrying.
- **Why not just read the SQLSTATE.** Drogon 1.9.13's Postgres driver (`PgBatchConnection.cc`, which vcpkg
  builds since `LIBPQ_SUPPORTS_BATCH_MODE=ON`, and `PgConnection.cc` alike) turns every server error into
  a plain `drogon::orm::Failure(PQerrorMessage(...))`. It never calls `PQresultErrorField(...,
  PG_DIAG_SQLSTATE)`. Only the MySQL and SQLite backends construct a `SqlError`, so for Postgres
  `sqlState()` was never available.
- **Mechanism.** `ApplySchema` now runs each schema statement (and the `schema_version` insert) through a
  temporary PL/pgSQL wrapper, `pg_temp.pareto_try_exec(stmt)`. Its exception block catches the error on the
  server and returns `SQLSTATE` and `SQLERRM` as an ordinary result row. The client then throws a
  `drogon::orm::SqlError` carrying that SQLSTATE. The wrapper is created and dropped inside the schema
  transaction. `IsLockTimeoutError` is now just "a `SqlError` whose `sqlState()` is `55P03`" and never reads
  the message. When every attempt timed out, `ApplySchemaWithRetry` throws a `SqlError` that keeps the
  55P03, so `SchemaApplyFailureMessage` still adds its long-transaction hint.
- **Tested against a really German server.** The dev `postgres:16-alpine` image is built without NLS and
  answers in English whatever `lc_messages` says. A new compose service, `postgres-i18n` (Debian
  `postgres:16`, `de_DE.UTF-8` generated with `localedef` at start, `lc_messages=de_DE.UTF-8`, tmpfs data,
  `127.0.0.1:5433`, override with `PARETO_TEST_I18N_DB_CONN`), backs two `[i18n]` tests:
  - a lock timeout is recognised and retried, and the log contains no English text
  - a missing file or bad SQL fails fast with no retry
  The service is opt-in through the compose profile `i18n`, so a plain `docker compose up -d` neither
  starts nor pulls it. Start it with `docker compose --profile i18n up -d postgres-i18n`. Without it, the
  `[i18n]` tests skip with a clear message. A unit test checks that the detector reads 55P03 and ignores
  the message, in both directions.
- **TEMPORARY privilege.** The wrapper lives in `pg_temp`, so applying the schema needs the `TEMPORARY`
  privilege on the database (PUBLIC has it by default). `ApplySchema` checks it first with
  `has_database_privilege`. If it is missing, `ApplySchema` stops before any DDL with "schema apply needs
  the TEMPORARY privilege on the database '<db>' (GRANT TEMPORARY ON DATABASE <db> TO <role>)" and does
  not retry. The test for this uses a throwaway role and database. The requirement is documented in
  `frontend/README.md` under "Schema and upgrades".

### 2026-10-04 — C++ SaaS app: PIT calibration card (frontend)
- New `PitCard` on the dashboard: a 10-bar PIT histogram (`pitHistogramOptions`, dashed "Expected if
  calibrated" line at n/10; `Chart.svelte` now registers ECharts' `MarkLineComponent`) with a verdict (KS vs the
  5% critical value) shown only when n >= 100. The miscalibrated sentence adds "the CLV range is corrected for
  this" only for conformal jobs (`Dashboard` takes `intervalMethod` from `JobView`). `pit` null or absent
  (older API) shows a one-line explanation instead. Types: `JobSummary.pit`; smoke script asserts the field
  (`null` for the 3-customer sample).
- Limitation: the PITs describe the fast estimator fitted on the earlier window; for MCMC jobs they indicate
  model-family calibration on the user's data, not the exact MCMC fit.

### 2026-10-03 — C++ SaaS app: PIT calibration diagnostic (backend)
- **What it is.** The conformal CLV-interval mode already backtests the upload (re-ingest as of
  `max_date − 26 weeks`, fit with the fast estimator, simulate each customer's purchase count over the next
  26 weeks, compare with what they actually bought) and computes a randomized PIT per customer. Under a
  calibrated model those PITs are Uniform(0,1). `ComputeCountIntervals` now also returns a summary of them
  (`CountIntervals::pit`, from the new pure `SummarizePits`): counts in 10 equal-width bins on [0,1] (bin k is
  [k/10, (k+1)/10), and u = 1.0 counts in the last bin), `n`, the one-sample Kolmogorov–Smirnov statistic
  against Uniform(0,1), and its asymptotic 5% critical value **1.36 / √n**.
- **Raw, pre-warp PITs.** The summary is of the PITs exactly as the backtest produced them, before they are
  used to warp the band, so it measures the model, not the recalibrated band. It is computed on the same
  vector after the band is built and never feeds back: the CLV intervals are byte-identical with and without
  it (tested). A failure in `SummarizePits` only drops the summary, never the interval.
- **Stored with the done flip.** New column `jobs.pit_summary JSONB` (schema version 1 → 2, pin test
  updated), written by the worker in the same guarded `UPDATE` as `status = 'done'` and `has_clv`, so a job
  the reaper failed meanwhile never exposes one.
- **Served on `/jobs/{id}/summary`** as an additive field `pit`: `{"bins":[10 ints],"n":…,"ks":…,
  "ks_critical_5pct":…,"calibrated":bool}` with `calibrated = ks <= ks_critical_5pct`, or `null`.
- **When it is null.** Interval mode `parametric` or `none`; no CLV (no amount column, or the spend model
  could not be fitted); conformal infeasible and fell back to parametric (history no longer than the 26-week
  window, fewer than 100 calibration customers or scorable PITs, an invalid as-of date, a failed backtest
  fit); cohorts above the interval size limit; jobs not done; and jobs finished before the column existed.
- **Caveat for the UI.** The backtest always uses the fast (amortized) estimator fitted on the earlier
  window, so the diagnostic checks the model's calibration on the user's earlier history, not the exact
  production fit (relevant when the job used MCMC).
- **`api_server` schema-failure message.** The "a long-running transaction may be holding the tables" hint
  is appended only when the failure was a lock timeout (`IsLockTimeoutError`); a missing schema file or an
  SQL error is reported as itself (`SchemaApplyFailureMessage`, unit-tested).
- **Review fixes (2026-10-04).** The backtest now clips its PITs to [0,1] (`ClipPitsToUnitInterval`, as
  the Python original's `np.clip(u, 0, 1)`). `randomized_pit`'s `below + tie * at` can round a hair past
  1, which would have made `SummarizePits` throw and silently drop the summary, and would have put a
  value outside [0,1] into the warp's calibration set. `PitSummaryResponse` returns `null` for a stored
  value of the wrong shape (bins not exactly 10 non-negative integers, n not a non-negative integer, ks or
  the critical value not numbers) instead of passing it through. New tests cover:
  - values within one ulp of every bin edge (some of which naive `floor(10u)` bins wrongly)
  - a hand-computed KS anchor
  - a test seam (`SetPitSummaryEnabledForTest`) that proves the conformal band is identical with the
    summary switched off
  - the reaped job's `error_reason` and the absence of results

### 2026-10-03 — C++ SaaS app hardening (final-review re-review minors)
- **Schema retry only on lock timeouts.** `ApplySchemaWithRetry` retries only Postgres lock_not_available
  (`IsLockTimeoutError`, SQLSTATE 55P03). A missing schema file or an SQL error is rethrown at once instead
  of after ~31 s of retries. (This entry used to say the "lock timeout" message text was matched as a
  fallback, which only worked with English server messages. Since 2026-10-04 only the SQLSTATE is read:
  see "Locale-independent lock-timeout detection" below.)
- **`schema_version` lookup follows `search_path`.** `CurrentSchemaVersion` uses `to_regclass('schema_version')`
  (unqualified, like the table's creation in `schema.sql`) instead of `public.schema_version`, so a
  database whose `search_path` puts another schema first is read consistently (it used to throw).
- **Export proxy releases its Agent on every outcome.** The private undici `Agent` is closed after a
  complete body and destroyed when the upstream body fails, when the consumer cancels (the upstream body is
  cancelled too), or when the API is unreachable. The export request now uses undici's own `fetch` with
  that Agent, so the two never come from different undici versions.
- **Node version.** `frontend/package.json` declares `engines.node >= 20.18.1` (undici 7's requirement);
  only Node 24 has been exercised.

### 2026-10-03 — C++ SaaS app hardening (final-review fixes)
- **Schema versioning; no DDL on a routine start.** Every `ALTER TABLE ... ADD COLUMN IF NOT EXISTS` takes an
  ACCESS EXCLUSIVE lock even when the column exists, and `api_server` re-applied the whole file on every
  start. Behind a worker's long result transaction that ALTER waited, every later `jobs` statement
  (heartbeats, claims, the reaper) queued behind it, and past the 120 s lease the reaper failed live jobs.
  Now a single-row `schema_version` table records the applied version (`kSchemaVersion` in `db.hpp`, bump
  it whenever `db/schema.sql` changes, and a test pins the file to it). `ApplySchema` checks it with a plain
  `SELECT` and runs no DDL when the database is current. When it must apply, it sets `lock_timeout` to 5 s
  and records the version in the same transaction, and `api_server` retries up to 6 times (1, 2, 4, 8, 16 s
  backoff) before exiting with a message saying a long transaction is holding the tables.
- **Only `api_server` applies the schema; the worker checks it.** The worker refuses to start (exit 1,
  "schema is out of date ... start api_server first") while `schema_version` is older than its own. Earlier
  entries and a `db/schema.sql` comment said a worker start applied the schema: it never did (both
  corrected, the CHANGELOG one in the Task 6b entry). **Upgrade order:** stop all old workers, start the new `api_server` (it applies the schema), then
  start the new workers. A new worker started first simply exits until `api_server` has run.
- **Refit button follows `can_refit` (audit M1, UI half).** `JobInfo` gains `n_customers` and `can_refit`;
  the "Refit with high-precision MCMC" button is shown only when the API says `can_refit: true` (an older API
  that omits it gets no button), so a job too large for MCMC or with a refit pending no longer offers one.
- **CLV tile needs a covered customer.** The Total CLV tile and the CLV histogram also require
  `quality_counts.ok > 0`: a Gamma-Gamma-fitted job whose repeat customers are all `clv_unavailable` shows
  "No customer has a usable spend estimate, so no lifetime-value figures." instead of "$0.00, covers 0 of N".
- **Upload cap default.** `PARETO_MAX_CONCURRENT_UPLOADS` defaults to IO threads - 1, at least 1 and at
  most 4, so upload validation can never occupy every IO thread (`/healthz` and polling stay responsive).
- **Export through the proxy uses its own connection.** Each `/api/jobs/{id}/export.csv` request goes
  through a private single-connection undici `Agent` (new dependency `undici`), so the export socket the API
  closes is never handed to another request; the pooled-socket reuse race noted below cannot hit the next
  request any more. Other requests use the default pool as before.
- **Worker startup.** Starting the reaper and lane threads is wrapped: a failure stops and joins whatever
  started and exits 1 (no `std::terminate` on a joinable thread). A comment in `worker.cpp` pins the
  no-deadlock dependency of the result write on ingest's sorted customer order.
- **ONNX "Schema error ... already registered" lines (corrected explanation).** The vcpkg `onnx` port
  registers the ONNX operator schemas statically, and ONNX Runtime registers them again explicitly into the
  same single registry; the second registration of each is rejected with that message and the first one
  wins, so behaviour is identical and there is no ODR problem. The fix is an overlay triplet that builds
  `onnx` with `-DONNX_DISABLE_STATIC_REGISTRATION=ON` and rebuilds `onnxruntime`; deferred as a follow-up.

### 2026-10-03 — C++ SaaS app hardening (Task 6b review fixes)
- **Redis host must be an IP literal.** `ParseRedisUri` checks the host with `inet_pton` (IPv6 when
  bracketed, else IPv4) and rejects anything else, e.g. `redis://localhost`, `redis://cache.internal:6379`
  or `redis://10.0.0.5/0` (whose host used to parse as `10.0.0.5/0`). trantor does not resolve names and
  silently turned such a host into `0.0.0.0`, i.e. possibly the local Redis. The error names the host, never
  the password.
- **Redacted Redis URIs in logs.** `RedactRedisUri` replaces the credentials with `***`; the worker's
  "Redis unreachable at ..." line uses it (the only place a URI was logged).
- **Every export closes its connection**, also over HTTP/1.0: an HTTP/1.0 keep-alive client used to get a
  length-less body that only ended at the idle timeout.
- **`Connection` header tokens.** A request whose `Connection` header lists `close` among other tokens
  (`keep-alive, close`, any case) is treated as asking for close.
- **Keep-alive trade-off.** Because an HTTP/1.1 export says `connection: keep-alive` but the server closes
  afterwards, a pooling client (undici) can occasionally reuse the socket before it sees the close; that one
  follow-up request then fails. The proxy does not retry it (a retry would have to buffer or replay the
  request and could not tell this case from a real API failure reliably), so this is a documented
  trade-off.
- **`PARETO_LOG_LEVEL`** (`trace|debug|info|warn|error`, any case; default `info`) sets `api_server`'s log
  level; an invalid value warns on stderr and uses `info`.
- **Known build issue (not hidden):** the first ONNX Runtime environment creation prints about 611
  `Schema error: Trying to register schema ... already registered` lines on stderr. *(Explanation corrected
  in the final-review fixes below.)*

### 2026-10-03 — C++ SaaS app hardening (Task 6b): export failure contract, strict Redis URI, proxy origin check, notes
- **Export failures are visible as failed downloads.** `GET /jobs/{id}/export.csv` used to end an export
  whose database read failed after the first page with an in-band `#ERROR: export interrupted` line inside
  an otherwise well-formed (complete-looking) chunked response. Drogon 1.9.13 cannot abort its own chunked
  stream (a 0 return always appends the terminating chunk; an exception kills the event loop), so for
  HTTP/1.1 the export now frames its own chunks and Drogon closes the connection after it: on a failure the
  stream stops without the terminating zero-length chunk and the server closes the connection, which curl
  (error 18), browsers and Node's `fetch()` report as an incomplete transfer. The SvelteKit proxy streams the
  body through, so the browser download fails the same way. The response header still says
  `connection: keep-alive` (unless the client sent `Connection: close`): with `connection: close`, Node's
  fetch (undici, the proxy) treats the server's close as the end of the body and would accept the cut-short
  file as complete. HTTP/1.0 clients (no chunked framing) still get the `#ERROR` line. Every export
  connection is closed after the download (no reuse). This also fixes a latent bug: a client that sent
  `Connection: close` used to get a `transfer-encoding: chunked` header with an unframed body.
- **Export cost.** (Superseded on 2026-10-04 by "stable export for any job size": every page is now an
  index range scan, measured 5-9 ms per page on a 100,000-row job, flat from first to last page.)
- **Strict `PARETO_REDIS_URI` parsing.** The port must be an integer in 1..65535 with nothing after it
  (`6379abc`, `99999`, `6379/0` are rejected; they used to become 6379, 34463 and 6379), the password is
  percent-decoded (`%40` = `@`), IPv6 hosts are accepted in brackets (`redis://[::1]:6379`), and another
  scheme or an empty host is an error. An invalid URI is reported on stderr with the reason (the password
  is never echoed), and `api_server`/`worker` exit 1 as before.
- **`PARETO_MAX_CONCURRENT_UPLOADS`.** A value that is not a positive integer still falls back to 4, but now
  logs a warning on stderr naming the bad value. `PARETO_API_HOST` must be an IP literal (documented).
- **Proxy same-origin check.** When the browser sends `Sec-Fetch-Site`, it alone decides whether the proxy
  marks a request `X-Pareto-Client: ui` (`same-origin`/`none` yes, anything else no); `Origin` is compared
  with the request URL only when `Sec-Fetch-Site` is absent. A production adapter-node build behind a
  TLS-terminating or host-rewriting proxy needs `ORIGIN` (or `PROTOCOL_HEADER`/`HOST_HEADER`) set (see
  `frontend/README.md`).
- **Frontend.** The CLV-range column is gated in one place (`CustomerTable`: `hasClv && hasClvInterval`);
  `Dashboard` passes the API's raw `has_clv_interval`.
- **Known limitation: legacy jobs.** A job finished before `jobs.has_clv` existed (`has_clv` NULL) whose
  upload had no amount column still shows a $0 Total CLV: the legacy fallback infers `has_clv` from "at
  least one row is `ok`", and such rows are `ok` with 0 CLV placeholders. A refit creates a new job, which
  records `has_clv`.
- **Notes on Task 6a changes.** (i) The new `forecast_results(customer_id)` index is built inside
  `ApplySchema`'s single transaction while `jobs` is locked, so the first `api_server` start on a
  large existing database blocks the API and workers until the build finishes. (ii) A `p_alive` that comes
  back NaN without throwing is now `forecast_unavailable` instead of being written as a scored NaN row.
  (iii) The requeue-sweep cost statement in the 6a entry below is corrected (four timeouts per job before,
  at most one per sweep now). `MarkJobFailed`'s comment now says that a timed-out UPDATE keeps its pooled
  DB connection until the row lock clears.
- **Logging and tests.** `api_server` (and the test server) log at INFO: the vcpkg Drogon build defaulted to
  DEBUG and printed a line per CSV export. The export test reads its raw socket to the end instead of
  closing it mid-stream, which removes the trantor `FATAL ... errno=10053` line each full test run printed.
  Mid-file `#include`s moved to the top in `test_db.cpp`, `test_queue.cpp` and `test_export_endpoint.cpp`;
  the test cleanup helper only looks at the test's own customers when re-pointing shared ones.

### 2026-10-03 — C++ SaaS app hardening (Task 6a): engine guards, single model load, sweep and cleanup fixes
- **Legacy jobs and `interval_mode`.** Job rows created before the `interval_mode` column existed got the
  column's default, `auto`, when the schema was applied. A refit of such a legacy job therefore copies
  `auto` and now produces a CLV interval (conformal or parametric), which the original job never had.
- **Simulator guards.** `SimulatePredictiveCounts` returns all-zero draws when `x`, `T`, the horizon or
  P(alive) is not finite, or when `r + x`, `alpha + T`, `s` or `beta + T` is not positive, instead of handing
  `std::gamma_distribution` an invalid parameter (undefined behaviour: on MSVC some of these hung forever).
  Poisson draws use a 64-bit count (a large mean overflowed the 32-bit `long` on Windows), and a non-finite
  mean draws 0.
- **One ONNX load and one P(alive) pass per job.** The worker loads the amortized model once per job, on
  first use, and shares it between the cohort fit and the interval backtest's calibration fit (it used to be
  loaded per fit). P(alive) for the final cohort is computed once (`AliveProbabilities`) and passed to both
  `ComputeCountIntervals` and `ComputeCohortForecast`; results are identical.
- **Interval notes.** A cohort whose as-of date is malformed or empty now falls back to the parametric range
  with a note naming the invalid as-of date (it was reported as an ingest failure of the backtest window).
- **Impossible dates.** `ShiftIsoDate` and `ingest_csv(path, as_of)` reject dates such as `2024-02-30`
  (previously silently normalised to the next month) with `IngestError`; pre-1970 dates work on Windows.
- **Ingest wording.** A bad amount is reported by **data row** (`... in data row 2`), counted without the
  header and blank lines, which Arrow skips; it was a misleading file "row" number.
- **Requeue sweep.** The first queue-membership check Redis cannot answer, or the first failed re-push, now
  ends the sweep (the next sweep retries), so a stalled Redis costs at most one 5-second timeout per sweep;
  the old code could spend up to four per remaining job (`LPOS`, then `LRANGE`, on each of the two lane
  lists). *(Corrected in 6b: this line used to say "two".)*
  `IsInQueue` falls back from `LPOS` to `LRANGE` only when Redis rejects `LPOS` with an error reply, never
  after a timeout or a broken connection. The sweep checks the worker's stop flag between jobs.
- **Bounded failure marking.** Marking a job failed waits at most 30 s for its UPDATE (logged if it gives
  up), so a lane thread can no longer block forever on a row lock or a stalled database.
- **Schema lock order.** `db/schema.sql` now changes `jobs` before `forecast_results` (the worker's result
  transaction locks them in that order), so applying the schema while a worker writes results cannot
  deadlock. New index `forecast_results(customer_id)`: without it every deleted customer row costs a full
  scan of `forecast_results` for the foreign-key check.
- **Storage.** `Put`'s temp file and `ResolveUploadDir`'s write probe are named with the process id plus a
  random tag and a counter, so an `api_server` and a `worker` sharing the upload directory cannot collide.
  The upload handler's orphan-file guard can no longer throw from its destructor. MCMC cleanup retries a
  delete that did not take (3 tries, 100 ms apart), since a child killed on timeout can briefly keep its
  Windows handle on the draws file.
- **Summary consistency.** `GET /jobs/{id}/summary` reports `has_clv_interval: false` whenever `has_clv`
  is false.
- **Tests clean up after themselves.** Tests that insert jobs (worker, refit, jobs, uploads, results,
  summary, export, integration) delete them, with their refits, results and customers, through a
  `ScopedJobCleanup` helper, also when an assertion fails; the requeue tests only ever consider the rows
  they created. A full `unit_tests` run no longer leaves job rows behind in the shared dev database.

### 2026-10-03 — C++ SaaS app hardening (Task 4): CLV semantics end to end
- **Non-positive spend (audit I3, worker side).** A repeat customer (`x > 0`) whose mean spend `m_bar` is
  `<= 0` (refund-heavy, e.g. 50, -80, 10) is now `data_quality = 'clv_unavailable'` with `0.0` CLV
  placeholders (point, lower, upper), instead of a negative CLV flagged `ok`. `insufficient_history` and
  `forecast_unavailable` still win when they apply. The Gamma-Gamma fit still excludes `m_bar <= 0` customers.
- **Job-level `has_clv` (audit I6).** New idempotent column `jobs.has_clv BOOLEAN`, set by the worker in the
  same transaction as the `done` flip (true only when the upload had an amount column AND Gamma-Gamma was
  fitted), so a rolled-back or reaped job never reports it. `GET /jobs/{id}` gains `has_clv`
  (`true`/`false` once done, `null` while queued/running/failed). Legacy done rows (`has_clv` NULL) are
  reported as "at least one row is `ok`", which is what the frontend used to infer.
- **Summary shape for jobs without CLV.** `GET /jobs/{id}/summary` gains `has_clv`. When it is `false`:
  `total_clv` is `null` (was `0`) and `histograms.clv_point` is `null` (was a histogram of zeros). Rows keep
  `clv_* = 0.0` and their quality; every other field is unchanged. When `has_clv` is `true` the response has
  exactly the previous field names and types plus `has_clv`.
- **Summary statistics (audit M7).** Mean P(alive), total expected purchases and their histograms now use
  every row except `forecast_unavailable` (previously `clv_unavailable` rows were also dropped, although
  their forecast is real). Total CLV and the CLV histogram still count `ok` rows only.
- **Frontend.** The tile is "Total CLV (repeat customers)". Two captions say what each statistic leaves out
  (forecast statistics: customers whose forecast could not be computed; CLV total: one-time buyers, repeat
  customers without a usable spend estimate, customers without a forecast). When `has_clv` is false the
  Total CLV tile, CLV histogram, CLV column and CLV range column are hidden and one line explains "No spend
  data in this upload, so no lifetime-value figures." The old "N customers have limited data" caption is
  replaced by the two per-statistic captions.

### 2026-10-03 — C++ SaaS app hardening (Task 3): API paging, streamed export, network exposure, request guards
- **Bounded paging (audit I5).** `GET /jobs/{id}/results` clamps `page_size` to 1-500 and `page` to a
  bound where the offset still fits int64; the offset is computed in int64 and bound as `bigint`, and the
  response echoes the clamped values. `page=3&page_size=1500000000` (previously a 500 from a negative
  OFFSET) now returns 200 with `page_size: 500`. Non-numeric, zero or negative `page`/`page_size` return
  400 `"page and page_size must be positive integers"` instead of silently falling back to the defaults.
- **Streamed export (audit M2).** `GET /jobs/{id}/export.csv` is sent with Drogon's `newStreamResponse`
  (chunked transfer) and reads keyset pages of 10,000 rows ordered by `(external_customer_id, customer
  id)`, so neither the whole result set nor the whole CSV is held in memory. The bytes are unchanged
  (header, quoting, formula-injection prefix). A database failure after the first page cannot become an
  HTTP error any more; the file then ends with an `#ERROR: export interrupted` line.
- **Upload memory and concurrency (audit M3).** `UploadStorage::Put` takes a `std::string_view`, and
  `POST /uploads` writes straight from Drogon's view of the body (no second full copy). At most
  `PARETO_MAX_CONCURRENT_UPLOADS` (default 4) uploads store and validate at once; beyond that the API
  answers 429 `"too many uploads in progress, retry shortly"`.
- **Loopback-only defaults and env config (audit I7).** `docker-compose.yml` publishes Postgres and
  Redis on `127.0.0.1` only (recreate the containers with `docker compose up -d` to apply). `api_server`
  listens on `PARETO_API_HOST` (default `127.0.0.1`) : `PARETO_API_PORT` (default 8080). Both binaries
  read `PARETO_DB_CONN` and `PARETO_REDIS_URI` (defaults: the dev values), and the Redis URI may carry a
  password (`redis://:<password>@host:port`). The frontend proxy default target is now
  `http://127.0.0.1:8080`. **Security note:** the dev Redis has no password and the dev Postgres
  password is fixed; for any deployment where either is reachable beyond loopback, set Redis
  `requirepass` (and pass it in `PARETO_REDIS_URI`) and a real Postgres password (`PARETO_DB_CONN`).
- **CSRF-style request guards (audit I7).** `POST /uploads` requires `Content-Type: text/csv` (415
  otherwise) and `POST /jobs/{id}/refit` requires `X-Pareto-Client: ui` (403 otherwise). A cross-origin
  page cannot send either without a CORS preflight, which the API never answers. `api.ts` adds the
  header to every request; the SvelteKit proxy adds it to same-origin requests and strips it from any
  request the browser marks as cross-site (`Origin` / `Sec-Fetch-Site`). The smoke script checks both
  guards.
- **API minors.** Over-long SQL lines re-wrapped and the refit handler's indentation fixed; new tests
  for the slow-lane 503 path and the refit "only a finished job can be refit" message; `.gitignore`
  covers `data/uploads/` and `data/test_*uploads*/`.

### 2026-10-03 — C++ SaaS app hardening (Task 2): job lifecycle, transactional writes, lane config
- **Atomic claim (audit I1).** The worker claims a job with
  `UPDATE jobs SET status='running', started_at=now(), heartbeat_at=now() WHERE id=$1 AND status='queued' RETURNING ...`.
  A job that is not `queued` (a duplicate queue delivery, a job the API already marked failed after an
  enqueue timeout, a finished job) is skipped untouched, so a failed job can no longer turn into `done`
  and an id pushed twice is processed once. Failure marking now only touches a job that is still `running`.
- **Heartbeat and reaper (audit C1).** New `jobs.started_at` / `jobs.heartbeat_at`. While a job runs, a
  heartbeat thread refreshes `heartbeat_at` every 30 s (`PARETO_HEARTBEAT_S`); it is joined before the
  final status update on every exit path. The `worker` sweeps once at startup and then every 30 s (every
  quarter lease if `PARETO_JOB_LEASE_S` is shorter than 120 s): a `running` job whose last sign of life is
  older than the lease (120 s, `PARETO_JOB_LEASE_S`) becomes `failed` with
  "worker interrupted, please resubmit" and its partial results are deleted. A killed worker therefore no
  longer leaves a job (or the refit gate) stuck forever. Live check: a refit killed mid-MCMC with a 10 s
  lease was failed 11 s after the kill, and a new refit of the same job was then accepted and finished.
- **Transactional, batched result writes (audit I8).** `ScoreCohortAndWriteResults` now computes every
  row first (`ComputeCohortForecast`, the unchanged per-customer data_quality / CLV / interval logic) and
  then writes in ONE transaction, 5,000 customers per statement (`unnest` arrays: customer upsert plus
  result insert in one round trip). A failure leaves no partial result set. In `ProcessOneJob` the
  results and the `done` flip commit together, and only while the job is still `running`, so a job the
  reaper failed keeps no results. Values reach Postgres bit-for-bit as before (shortest round-trip text).
- **Refit race and hopeless refits (audit M1).** Partial unique index `jobs_one_pending_refit` (one
  `queued`/`running` refit per source job); the refit handler turns its violation into the existing 409
  "a refit of this job is already in progress" (the old SELECT pre-check is gone). Duplicate pending
  refits left by the old race are marked failed before the index is built. `jobs.n_customers` is stored at
  upload time (copied onto refits); a refit of a cohort above 20,000 customers returns 409
  "this cohort is too large for the high-precision fit". `GET /jobs/{id}` adds `n_customers` and
  `can_refit` (done, not already MCMC, within the size limit, no refit pending).
- **Lane configuration (audit I2).** `PARETO_FAST_WORKERS` and `PARETO_SLOW_WORKERS` are both clamped to
  1-16 (junk falls back to the defaults 2 and 1). This supersedes the worker-lanes entry below: `0` no
  longer disables the slow lane, which used to leave every refit and mid-sized auto upload `queued` forever.
- **Lane plumbing.** Lane threads are started by `StartLanes` (tested end to end on the test queues) and
  all worker log lines go through `LogLine`, serialised by a process-wide mutex.
- **Lost queued jobs are re-enqueued (review follow-up).** A job can stay `queued` with no queue entry: a
  worker popped it and died before claiming it, the API died between the INSERT and the RPUSH, or Redis
  was restarted or flushed. Each reaper sweep now also takes up to 500 `queued` jobs older than
  `PARETO_REQUEUE_AFTER_S` (default 180 s) and RPUSHes those found on neither list (checked with `LPOS`;
  an `LRANGE` scan is used if `LPOS` is rejected) onto the lane the API would pick. A legacy job without
  `n_customers` goes to the slow lane only when `fit_mode` is `mcmc`. New `jobs.requeued_at` limits this to
  one push per job per interval. A duplicate delivery is harmless because the claim is atomic. The reaper
  uses its own Redis client. Note: on a shared dev database, old `queued` rows left by test runs are
  pushed onto the production queues the first time the worker starts, and then fail or finish normally.
- **Other review fixes.** `completed_at` on the done flip uses `clock_timestamp()` (wall time of the
  update, not the transaction start). The refit handler, when its INSERT fails, also asks the database
  whether a refit is pending if the error does not name the index (`IsPendingRefitConflict`; the index
  name is the shared constant `kPendingRefitIndex`). A source row that vanished mid-request now returns
  404 instead of 500. When the schema resolves old duplicate pending refits, it keeps a running refit over
  a queued one. The heartbeat thread body can no longer throw. A commit that is never confirmed is
  logged as "commit result unknown", and the job is marked failed only if it is still running.
  `ApplySchema` runs in one transaction with `client_min_messages = warning`, so idempotent re-applies no
  longer print `NOTICE ... already exists, skipping`.

### 2026-10-03 — C++ SaaS app: MCMC file hygiene and refit upload check
- **Closes two Phase 6 caveats.** (1) `mcmc/<job>_cohort.csv` and `mcmc/<job>_fit.json` were never
  deleted; `RunMcmcFit` now removes both on every exit path (success, timeout, non-zero exit, bad
  JSON, no output, internal error) via an RAII guard, and also removes a partial
  `mcmc/<job>_draws.npz` on every failure. Cleanup is best-effort and never throws. (2)
  `POST /jobs/{id}/refit` now returns 409 `{"error":"the original upload is no longer available"}`
  when the source upload is gone, before inserting a job or enqueuing anything.
- **Draws kept on purpose.** On success the draws file is retained: `jobs.mcmc_draws_path` points at
  it for future use. No retention or expiry policy is added here.
- **`UploadStorage::Remove(key)`** (pure virtual; `LocalDiskStorage` ignores a missing file and
  filesystem errors, and refuses absolute keys or keys with a `..` component).
- **Tests.** Storage remove (including no root escape); intermediates gone after each MCMC path
  (new fixtures `failing_`, `badjson_`, `nooutput_mcmc_cli.py`); refit 409 with no row and an empty
  slow queue. The existing refit tests now store their upload in the test server's storage.

### 2026-10-03 — C++ SaaS app: worker lanes (fast jobs no longer wait behind MCMC)
- **Two lanes.** The API routes a job at upload time to the fast queue (`kJobQueueKey`) or the slow
  queue (`kSlowJobQueueKey`, every MCMC fit and every refit); the `worker` binary now runs one
  `RunWorkerLoop` thread per lane slot, each with its own Redis client and a shared Postgres client.
  This removes the old "worker is single-threaded, so a high-precision (MCMC) job blocks every job
  queued behind it" Phase 6 caveat (a run can last up to `PARETO_MCMC_TIMEOUT_S`, 600 s by default).
- **Env vars.** `PARETO_FAST_WORKERS` (default 2, at least 1) and `PARETO_SLOW_WORKERS` (default 1;
  0 disables the slow lane; every MCMC fit and refit then stays `queued` indefinitely, because the
  API still routes them to the slow queue), both clamped to 0-16.
- **Measured.** With the real MCMC CLI on an 80-customer cohort (about 6 s end to end), a tiny fast
  upload submitted just after the MCMC job began running finished 1.1 s after submission, while the MCMC job
  was still running and finished about 3.7 s after that.
- **Tests.** `RunWorkerLoop` processes a job and exits on stop; a fast job completes while a
  slow-lane job (10 s sleepy fake CLI) is still `running`; a malformed queue entry does not end the loop.
- `LocalDiskStorage` is stateless apart from its root path (`create_directories`/`ofstream`/`exists`
  only), so one instance is safely shared by all lane threads.

### 2026-10-03 — C++ SaaS app: CLV interval modes
- **`interval_mode` = auto | conformal | parametric | none** on `POST /uploads?interval_mode=`
  (default `auto`; refit inherits it). `GET /jobs/{id}` now also reports `interval_mode`,
  `interval_method` (what was actually produced, null for `none`) and `interval_note`. The upload
  page has a "CLV range" selector (hidden without an `amount` column) and the job page shows a
  "Calibrated" or "Model-based" badge plus any note.
- **Method.** A C++ simulator takes the population parameters (r, alpha, s, beta) as plug-in point
  estimates and, per customer, draws `kIntervalDraws = 500` replicates of (alive, lambda, mu, life, N);
  CLV bands are quantiles of simulated future purchase counts times expected spend (`parametric`).
  `conformal` first runs a temporal backtest on the upload itself (fit on an early window with the
  fast estimator, score the later one), turns the resulting PITs into a monotone warp of the quantile
  levels, and applies the warp to the final forecast so the 90% band is calibrated on the user's own
  history. The pooled warp gives marginal (population-wide), not per-customer, coverage; the
  simulator counts transactions while the backtest outcome counts distinct purchase days; and
  calibration only covers customers acquired more than one horizon before the as-of date.
  Cohorts with no `amount` column (or no fittable spend model) get no interval at all.
- **Fallbacks.** `auto` uses `conformal` when the history allows and otherwise falls back to
  `parametric` with an `interval_note` (e.g. history not longer than 26 weeks, or fewer than
  `kMinCalibrationCustomers = 100` customers with pre-backtest history); explicit `conformal` falls back the same way; above
  `kIntervalMaxCustomers = 100000` no interval is fitted.
- **Limits.** Spend uncertainty is excluded (expected spend is a point value), and so is parameter
  uncertainty (population parameters are plug-in point estimates); the backtest always
  uses the fast estimator, so with `fit_mode=mcmc` the warp is approximate for the MCMC-fitted
  forecasts; the backtest PITs could later feed the deferred PIT diagnostic.
- **Measured** (live stack; ad-hoc runs outside `smoke.mjs`, wall-clock upload to done).
  `smoke.mjs` uploads the 3-customer `models/ingest_sample.csv`, so it only ever exercises the
  parametric fallback (the 26-week rule: `auto` gave `parametric` with "Calibrated range unavailable:
  the upload does not contain more than 26 weeks of history...") and never `conformal`. Conformal was
  checked ad hoc on the 1,525-customer `data/groceryElog.csv` plus a synthetic `amount` column, with
  `fit_mode=fast` (`fit_method=amortized` on every run), two passes: `none` 10.2 / 9.3 s,
  `parametric` 8.5 / 9.2 s, `conformal` 9.4 / 10.4 s (`interval_method` as requested, no note). So the
  interval stage adds roughly 0-1 s over `none`, within run-to-run noise, and `kIntervalDraws = 500`
  stays; the ~9 s is the fast fit/job pipeline itself at this size (a 50-customer job takes 0.5 s). The
  default `fit_mode=auto` picks MCMC here (`fit_method=mcmc`, 15.9 s with `interval_mode=none`).
  A 50-customer ad-hoc upload (`conformal`) hit the `kMinCalibrationCustomers` check (fewer than 100 customers with history before the backtest
  window): `parametric` with "too few customers (50) had history before the 26-week backtest window",
  0.5 s. That branch is now also covered by a unit test; the sibling "too few scorable customers"
  branch (after PIT filtering) is not exercised. Suite: C++ 109 test cases / 9564 assertions, frontend 76 tests;
  `smoke.mjs` gained a parametric-interval leg and a bogus `interval_mode` 400 leg.

### 2026-10-02 — C++ SaaS app: spec phase 6, high-precision MCMC path
- **Optional MCMC fit via a Python subprocess** (branch `worktree-amortized-onnx-cpp-inference`).
  `src/mcmc_cli.py` wraps `estimate.fit_mcmc` (cohort CSV in, posterior-mean `r, alpha, s, beta`
  JSON + a draws `.npz` out). The worker (`cpp/src/mcmc_fit.cpp`, `subprocess.cpp`) spawns it with
  a kill-on-timeout, then scores with the existing closed-form C++ code using those parameters.
- **One setting, three triggers.** `jobs.fit_mode` in {auto, fast, mcmc}: a precision dropdown on the
  upload page (`POST /uploads?fit_mode=`), `auto` choosing MCMC for 50-2000 customers
  (`cpp/src/fit_policy.cpp`), and `POST /jobs/{id}/refit` + a "Refit with high-precision MCMC"
  button on a finished job. `GET /jobs/{id}` now reports `fit_mode, fit_method, fit_note,
  source_job_id`.
- **MCMC never fails a job.** No Python, timeout (`PARETO_MCMC_TIMEOUT_S`, default 600), non-zero
  exit or bad output falls back to the amortized fit and sets `fit_note`. An explicit `mcmc` request
  above 20000 customers is also downgraded with a note. Env overrides: `PARETO_PYTHON`,
  `PARETO_MCMC_CLI`.
- **Posterior draws are kept** (`mcmc/<job>_draws.npz`, path in `jobs.mcmc_draws_path`) for the
  upcoming conformal CLV interval; nothing reads them yet.
- **Measured** (live smoke, 400-customer synthetic log): MCMC refit 5.1 s; `auto` picked MCMC.
  Suite: C++ 90 test cases / 1981 assertions, frontend 69 tests, pytest `test_mcmc_cli` 3.

### 2026-09-25 — research-paper-tracker: full review + rework, new Coverage page
- **Full read-through of `research-paper-tracker/`** (`src/`, `tools/curate.py`,
  `tools/genealogy/`, the three config files, the GUI) produced 16 findings — correctness
  bugs (partial API results discarded on a rate-limit failure; a bad category config
  aborting the whole run and skipping `record_run`; lossy cross-source dedup that
  picked one whole record instead of merging complementary fields; permanent duplicate
  rows when a preprint later gets a DOI), recall gaps (no abstract backfill; no use of
  OpenAlex's own topic `concepts`; hand-drifted OpenAlex/Crossref query text per
  category), zero test coverage, no config validation, and downloader/housekeeping
  items (no direct Unpaywall query; a silently-swallowed Sci-Hub failure reason;
  unpinned `lxml`). All 16 implemented:
  - `src/config.py`: upfront validation (`ConfigError`) for `settings.yaml`/
    `categories.yaml`/`journals.yaml` — a typo now fails before any API call, not as a
    bare `KeyError` mid-run.
  - `src/sources/openalex.py` + `arxiv.py`: paging keeps already-fetched pages on a
    later rate-limit failure instead of discarding them; jittered backoff; per-module
    `CALLS_MADE` counters; OpenAlex now also fetches `concepts` (topic tags) as a
    secondary relevance signal; arXiv gained proper `date_to` bounding.
  - `src/sources/semanticscholar.py` (new): best-effort abstract backfill by DOI/arXiv
    id when both OpenAlex and Crossref return none — a title-only record otherwise
    silently weakens `match.py`'s scoring.
  - `src/run.py`: per-category try/except (isolated like feed errors already were);
    an in-run feed-result cache so identical `(source,mode,query,window)` requests
    aren't re-fetched; `_merge()` replaces the old all-or-nothing `_better()` pick when
    the same paper arrives via two feeds; the `min_publication_date` floor is now
    enforced on every run, not just the first; an end-of-run API-call budget report
    against the documented shared OpenAlex daily limit.
  - `src/downloader.py`: Unpaywall queried directly by DOI as a tier between
    OpenAlex's cached OA link and Sci-Hub; the Sci-Hub failure's root-cause exception
    is now logged (debug level) instead of silently swallowed.
  - `tools/curate.py`: new `--dedupe-check` (audit-only, `possible_duplicates.csv`) —
    normalized-title matching across different `uid`s (e.g. an arXiv preprint later
    reached again via a DOI source), never auto-merged.
  - `config/categories.yaml`: fixed the OpenAlex/Crossref query-text drift per
    category (the same class of bug behind the earlier RFM scope-leak) — broadened
    Crossref's wording to match OpenAlex's, safe because `require_all` still gates
    admission either way.
  - **Tests, from zero:** `pytest.ini` + `conftest.py` + `tests/` (config, match/rank,
    store incl. new tables, the `.bib` parser, the refresh-window calc, `_merge`), plus
    `tests/test_golden_set.py` — representative (not real-text) fixtures per live
    category, including the exact bare-RFM+clustering and pure-contractual-churn
    near-misses that caused the earlier incident, so a future silent term-drift edit
    fails a test instead of costing another manual curation pass. 44/44 passing.
  - `requirements.txt`: pinned `lxml` (feedparser's more robust XML backend).
- **New: the Coverage page** (third GUI tab), the reason for the rework — a single
  board split into the two research tracks via each category's new `group:` field
  (`nbd` / `causal`), listing every tracked paper once with three independent flags:
  **Read** (skim), **Analyzed** (a new `paper_state.analyzed` column — deep-dived, not
  just skimmed), and **Used** — auto-detected by cross-referencing the paper's DOI/
  arXiv id/normalized title against that track's manuscript `.bib`
  (`paper/refs_phase2.bib` for nbd, `paper_gear2/refs_gear2.bib` for causal; new
  `src/citations.py`, a small brace-aware parser, no new dependency), with a manual
  3-state override (`paper_state.used_override`) for anything that doesn't clean
  DOI/title-match. Verified end-to-end against both real `.bib` files (40 + 17 entries
  parsed clean) and against a throwaway DB: a real cited DOI correctly badges
  "Used ✓", an uncited one doesn't.
- Schema additions (`src/store.py`, migrated in-place, no data loss): `paper_state.
  analyzed`, `paper_state.used_override`, `paper_aliases` (dedupe-check's output,
  read-only for now), `api_calls` (the budget tracking table).

### 2026-09-21 (same day, later — X5 RetailHero landed: the sharpest confirmation of the three)
- **The author supplied the X5 RetailHero competition data directly** (`retailhero-uplift.zip`,
  4.5GB compressed; extracted `clients.csv`/`uplift_train.csv`/`purchases.csv` — a 45.8M-row
  transaction log — into `data/x5/`, added to `.gitignore` along with the source zips). Schema
  matched exactly what `src/run_uplift_x5.py` was written to expect ahead of time (200,039
  clients, randomized 50/50 `treatment_flg`, binary `target`) — the script ran with **zero code
  changes**.
- **Result: the sharpest of the three real-data confirmations.** Every uplift estimator scores
  clearly positive Qini AUC (X-learner 0.0109, causal-forest 0.0107, T-learner 0.0096, consistent
  across all 3 seeds individually) while **predicted-value targeting is negative on every single
  seed** ($-0.0058$, $-0.0084$, $-0.0076$) — worse than an uninformed random policy (Qini
  $\approx 0$, sanity check passes), not merely worse than uplift. A real-data instance of the
  *synthetic* sleeping-dogs pathology (random beats value-targeting once negative-effect customers
  are in the mix), except emerging from real customer behavior rather than a designed DGP feature.
  `results/gear2_x5_summary.csv` written.
- **Caught and fixed a transcription error** while writing this up: an early draft of the
  `GEAR2_STAGE_A_RESULTS.md` table had the X-learner/causal-forest Qini values swapped relative to
  the actual script output — corrected before it propagated into the paper.
- **All markdown drafts + the LaTeX manuscript updated** with the real numbers: `results.md` (new
  Table 9 + prose), `introduction.md` (contribution #5), `discussion.md` (Fourth finding +
  Limitations, including a new honest caveat that X5's outcome is binary purchase, not a monetary
  metric, so it corroborates the ranking claim but not a value-specific one), `abstract.md`.
  `src/make_gear2_figures.py`'s `fig_real_data()` extended to a 3-panel figure (X5's panel shows
  the negative-value-targeting bar crossing zero). **All PLACEHOLDER markers in
  `manuscript_gear2.tex` resolved** — recompiles clean: 21 pages (was 20), 0 undefined
  references/citations, 0 BibTeX warnings. Full test suite still 61/61 passing.

### 2026-09-21 (later session — LaTeX'd into a compiling rough manuscript)
- **`paper_gear2/manuscript_gear2.tex`** — assembled all five markdown drafts into a single-file
  Springer sn-jnl (sn-basic, author-year) manuscript, mirroring `paper/manuscript_phase2.tex`'s
  build convention but fully self-contained (own `.cls`/`.bst` copies, own bib, own figures dir).
  8 booktabs tables, 4 figures (copied from `results/figures_gear2/`), cross-references throughout
  (`\ref`/`\label`) instead of the markdown drafts' prose section pointers.
- **`paper_gear2/refs_gear2.bib`** — 17 entries, every one verified against a primary source
  (publisher DOI page, arXiv abstract page, or — for the closest-comparator paper — the article's
  own Dublin Core / citation metadata fetched directly, after a search-engine-synthesized author
  attribution looked unreliable and was independently confirmed rather than trusted) before being
  entered. No fabricated bibliographic details.
- **Compiles clean via `latexmk -pdf manuscript_gear2.tex`**: 20 pages, 0 undefined references or
  citations, 0 BibTeX warnings. Fixed one BibTeX cosmetic bug along the way (`arXiv:2603.22900` /
  `arXiv:2406.01933` were losing their decimal point when embedded in a `journal` field with no
  volume/number/pages set — moved to a `note` field, which resolved it).
- sn-jnl/Springer used here as a **working template only** — venue remains explicitly deferred
  (`GEAR2_ROADMAP.md §7` item 6). `outline.md` updated with the concrete "what's left" list:
  fill the X5 placeholder (3 grep-able spots), a cover-to-cover proofread of the assembled PDF, an
  abbreviations/notation appendix + disclaimer block, minor LaTeX polish, a submission-day novelty
  re-sweep, then the venue decision.

### 2026-09-21 (later session — full first-pass draft complete: Introduction, Discussion, Abstract)
- **`paper_gear2/introduction.md`** — Introduction (the prediction-vs-decision gap, the four
  customer-type framing, a 5-item contributions list citing the real headline numbers) and Related
  Work (causal-ML/uplift lineage, the calibration-of-effects lineage, and the novelty re-sweep's
  lead-comparator differentiation against the structural-Bayesian endogenous-CLV paper, folded in
  as prose rather than left as a bullet list).
- **`paper_gear2/discussion.md`** — Discussion (§6.1 summary of the four findings, §6.2 a concrete
  managerial decision rule, §6.3 methodological implications incl. the budget-matched-comparison
  lesson learned from this session's own Dunnhumby cost-sweep correction) and Conclusion.
- **`paper_gear2/abstract.md`** — written last, per the paper's own draft order.
- **Result: a complete first-pass draft** across all five files (`methods.md`, `results.md`,
  `introduction.md`, `discussion.md`, `abstract.md`). One placeholder threads through Results
  Part IV / Discussion §6.4 / the Abstract for X5's pending numbers — explicitly marked in each
  location, not fabricated. `GEAR2_ROADMAP.md` and `outline.md` updated to track what's left: fill
  the X5 placeholder (or defer it explicitly), a cross-file consistency proofread, then the venue
  decision (still last).

### 2026-09-21 (later session — Results section drafted)
- **`paper_gear2/results.md`** — all five Results parts drafted, sourced to
  `GEAR2_STAGE_A_RESULTS.md`/the CSVs, mirroring `methods.md`'s notation: Part I (prediction≠
  decision, Tables 1-2, the −58.1× oracle sleeping-dogs finding + the δ-sweep stability check),
  Part II (the three-tool regime map, Table 3, + the econml≡causalml library bake-off), Part III
  (calibration of the effect, Table 4, the 1,200-tree coverage confirmation + conformal repair),
  Part IV (external validity — Dunnhumby DR incl. the new cost-sweep table and its corrected
  "budget-matched comparison" framing, Hillstrom Qini, and an honest **placeholder** for X5 since
  its data isn't downloaded yet — not fabricated), Part V (the RFM-vs-BTYD-state ablation). Cross-
  checked the specific numeric claims made in prose (the ~2× causal-forest-vs-meta-learner rank
  gap, the $225/0.7=$322 crossover, the sleeping-dogs random-beats-value ordering) against source
  data before writing them.

### 2026-09-21 (later session — title, X5, per-contact cost, novelty re-sweep)
Four author decisions actioned in one pass:
- **Title confirmed:** *"Deus Ex Machina: Calibrated Causal Targeting on the Buy-Till-You-Die
  State."* Updated in `paper_gear2/outline.md` and `methods.md`.
- **X5/RetailHero: include.** `sklift.datasets.fetch_x5(download_if_missing=True)` confirmed
  hanging on the login redirect (45s timeout, no partial download). Wrote
  `src/run_uplift_x5.py` — a ready-to-run ingestion + Qini-scoring script (mirrors
  `run_uplift_hillstrom.py`'s randomized-assignment evaluation), with column-alias handling
  across competition-data revisions and a clear `FileNotFoundError` pointing to the setup steps
  (register at ods.ai, unzip into `data/x5/`). Blocked only on the manual download itself.
- **Per-contact cost added to the Dunnhumby comparison.** `dr_values()` (`run_uplift_dunnhumby.py`)
  and `prescriptive.dr_policy_value` both gained a `cost=` parameter (default 0.0, backward
  compatible) charged per contacted customer. Re-ran the full cost sweep
  (`cost ∈ {0,1,2,5,10,20,50,100}`) → `results/gear2_dunnhumby_cost_summary.csv`. **Finding
  (reframes the original hope in §4.3):** treat-all does not flip to losing within any realistic
  cost — the crossover is ≈$322/household — because treat-all (100% contacted) vs. a 30%-budget
  policy was never a fair, budget-matched comparison. The defensible claim is the budget-matched
  one: uplift beats value and random at *every* cost level, by construction (shared cost term
  doesn't change a ranking). `GEAR2_STAGE_A_RESULTS.md §4.1` updated with the real table and the
  corrected framing. 2 new tests in `tests/test_gear2.py` (61/61 passing).
- **Novelty re-confirmed via a bounded 11-search deep dive.** New
  `deep_research/GEAR2_NOVELTY_RESWEEP.md`. Verdict: holds. Found one closely-adjacent paper (a
  structural-Bayesian CLV-under-endogenous-marketing paper covering Pareto/NBD + BG/NBD +
  heterogeneous effects — the closest prior work, now the lead Related-Work citation with an
  explicit differentiation paragraph) and ~6 further must-cite-but-not-competing papers (the
  CATE-calibration lineage: Xu & Yadlowsky 2022, isotonic/orthogonal causal calibration; causal
  survival forests and 2026 survival off-policy evaluation, flagged as a named censoring
  limitation; a concurrent KDD 2026 semi-synthetic structural-bias uplift-evaluation paper).
  `CAUSAL_ML_LITERATURE.md §6` and `outline.md`'s Related Work section updated accordingly.

### 2026-09-21 (later session — DGP bug fix + paretonbd prescriptive module)
- **Fixed the `simulate_intervention.py` clip-floor bug** flagged (not fixed) in the earlier
  2026-09-21 session: `mu1`/`lam1` were floor-clipped at an absolute `1e-4`, which could exceed
  `mu0*(1-eff)` for the rare customer whose drawn `mu0` was already below that floor (the Gamma(mu)
  heterogeneity tail runs down to ~1e-7), inverting the treatment's direction for that customer.
  Fixed by flooring at a genuine underflow guard (`1e-9`) instead of an absolute value that could
  exceed the intended shifted rate — `eff` is already clipped to (-0.95, 0.95) upstream, so the
  multiplicative transform is provably positive and bounded away from zero on its own.
  - Added 2 regression tests to `tests/test_gear2.py`: a strict zero-negative-CATE invariant for
    the homogeneous case (was a >0 tolerance before, to accommodate the bug), and an explicit sweep
    over 8 seeds confirming customers with `mu0 < 1e-4` no longer get an inverted-direction CATE.
    Full suite: 55/55 passing.
  - **Spot-checked, not fully re-run:** re-ran the exact delta=0.5/5-seed/12-family subset the
    published `results/gear2_uplift_summary.csv` aggregates are drawn from (60 cells, 660 rows,
    to a scratch file, not overwriting the published CSV) and compared head to head. Differences
    are noise-level and every headline ordering is unchanged (causal methods still best;
    value-targeting still ~-55x oracle under sleeping dogs; uplift > value > random throughout).
    **`GEAR2_STAGE_A_RESULTS.md` and the published CSVs stand as-is — no full factorial re-run.**
- **Built the `paretonbd` prescriptive module** (`src/prescriptive.py`, Gear 2 roadmap §3 item 20)
  per the user's explicit choice to do this now rather than defer it (unlike Gear 1's analogous
  package API, which stays deferred). Consolidates the Stage A/B estimator and policy-evaluation
  code behind a stable, tested, documented API: `estimate_uplift` (T/X/DR-learner + causal-forest
  dispatch across econml/causalml), `target_policy` (margin/cost threshold or budget-constrained
  top-k), `dr_policy_value` + `fit_dr_nuisances` (the Dunnhumby doubly-robust logic, generalized),
  `oracle_policy_value` (the Stage-A ground-truth check), `qini_auc`/`qini_curve` (thin
  scikit-uplift wrappers), plus re-exports of `structural_btyd_cate`/`conformal_ite`. Documented in
  `docs/api_reference.md` and `docs/uplift.md`; tests in `tests/test_gear2.py`.

### 2026-09-21 (Gear 2 engineering debt: deps, tests, figures, docs)
- **Closed out the remaining Gear 2 engineering items** flagged in `GEAR2_ROADMAP.md` (A0's pin
  sub-item, A9). This is bounded engineering catch-up on the already-complete Stage A/B research,
  not new research: no new findings, just tests/figures/docs/deps for what was already built.
  - **Pinned deps** — new `causal` optional-dependency group in `pyproject.toml` (econml, causalml,
    lightgbm, xgboost, shap, scikit-uplift, joblib), matching the versions smoke-tested 2026-09-20.
  - **`tests/test_gear2.py`** — 12 fast, deterministic tests: `simulate_intervention` (shapes,
    dead-at-T customers get zero CATE, randomized-vs-confounded bias, the sleeping-dogs negative
    segment vs. a small numerical floor-clip artefact in the homogeneous case — see below), both
    novelty estimators (`structural_btyd_cate`, `conformal_ite`), the harness's pure functions
    (`features`, `policy_pct_oracle`), and `run_uplift_dunnhumby.dr_values` (recovers the true
    policy value exactly when nuisances are correct, on a synthetic check). A 13th test smoke-fits
    `fit_estimators` end-to-end, skipped if the `causal` extra isn't installed. Full suite
    (54 tests, incl. the 42 Phase 2 tests) passes.
  - **Found (not fixed) a minor DGP edge case:** in `simulate_intervention.py`, `mu1` is clipped to
    a floor of `1e-4`; for the rare customer whose drawn `mu0` is already below that floor, the
    clip can invert the direction of a positive-delta (mu-lowering) treatment for that customer
    specifically — a tiny-magnitude artefact (~3.8% of alive customers, mean effect ≈ -0.015 vs. a
    typical ATE ≈ 0.11 at N=1500), unrelated to the real, large, by-design sleeping-dogs negative
    segment (mean ≈ -0.53). Very unlikely to affect the already-reported Stage A aggregates
    (N=6000, 10-15 seeds per cell), but not silently patched here since Stage A's results are
    already finalized in `GEAR2_STAGE_A_RESULTS.md` — flagged for the author to decide whether it's
    worth a follow-up fix + re-run before the Gear 2 paper is written.
  - **`src/make_gear2_figures.py`** — 4 figures to `results/figures_gear2/` (kept OUT of
    `paper/figures/`, since Gear 2 is a separate paper from the Phase 2 manuscript): the headline
    prediction≠decision policy-value-by-structure chart, the calibration-repair chart (coverage90,
    causal-forest vs. conformal-ITE, randomized vs. confounded), the Dunnhumby+Hillstrom real-data
    validation panel, and the RFM-vs-BTYD-state feature-ablation chart.
  - **`docs/uplift.md`** — monograph-style doc (mirrors `docs/conformal.md`) summarizing the module,
    API, Stage A+B findings, and reproduce commands; explicitly scoped as Gear 2 / a separate future
    paper, not part of the Phase 2 submission.
  - **`GEAR2_ROADMAP.md` updated** to mark A0/A9 done and Stage B's auto-fetchable portion complete
    (it previously only said this in `CHANGELOG.md`/`ACTION_BOARD.md`, not in the roadmap doc
    itself). Remaining Gear 2 items are now all 🧑/paper-scale (X5 manual download, the `paretonbd`
    prescriptive module, drafting the paper) — not further bounded engineering tasks.
- **Started the Gear 2 paper** (`paper_gear2/`, deliberately separate from `paper/`'s Phase 2
  submission) — `outline.md` (full skeleton + results-to-asset map, mirroring
  `paper/phase2_outline.md`'s "skeleton first, every number sourced" convention) and `methods.md`
  (the full Methods section: the prediction-vs-decision framing, the intervention DGP + the
  2026-09-21 clip-floor fix noted inline, the three estimator families, the policy layer, and the
  evaluation metrics — all sourced to `GEAR2_STAGE_A_RESULTS.md`/`gear2_*_summary.csv`). Flagged 5
  open author decisions in `outline.md §3` (title, venue, X5 inclusion, Dunnhumby per-contact
  cost, novelty-claim re-sweep) that block Results/Intro/Discussion — did not draft past those
  without the author's input, per the recommended draft order (Methods → Results → Intro →
  Discussion → Abstract).

### 2026-09-20 (later session — Gear 2 groundwork: causal-ML corpus, tooling, datasets, coverage)
- **Gear 2 kickoff (prescriptive/causal-ML phase).** New direction: uplift/CATE on the BTYD state to
  turn calibrated forecasts into retention *decisions*. Detailed plan in
  `deep_research/GEAR2_ROADMAP.md` (gates implementation); memory `gear2-causal-roadmap`.
  - **Env:** installed & smoke-tested **econml 0.17.0 + causalml 0.17.0** on Py 3.13 (causalml built
    from source; lightgbm 4.7.0 + xgboost 3.4.1 + shap came along — Gear 1 had lacked lgbm/xgb).
    Smoke test on a known-effect toy DGP: the two libraries agree *exactly* on a matched base learner
    (rank-corr 1.000); the lever is the estimator (causal-forest DML beat meta-learners ~3× on PEHE).
- **Causal-ML literature pull** (`deep_research/CAUSAL_ML_LITERATURE.md`) — the Gear 2 analogue of the
  churn LITERATURE_MATRIX: motivating marketing line (Ascarza 2018 *Retention Futility*; Devriendt
  *stop predicting churn, use uplift*; Lemmens–Gupta profit churn), estimator taxonomy (S/T/X/R/DR
  learners, causal forest, DML, uplift trees), policy learning + Qini/RATE, calibration-of-effects
  (Lei–Candès, Alaa conformal meta-learners) as our differentiator, a reading path, and a provisional
  novelty position.
- **Two tooling inventories** — `TOOLING_CAUSAL_ML.md` (econml/causalml/sklift/DoWhy/DoubleML/grf +
  what we'll use) and `TOOLING_NONCONTRACTUAL.md` (R BTYD/BTYDplus/CLVTools; Py lifetimes→btyd/
  PyMC-Marketing; the calibration-eval gap; the ML-CLV stack). Prose companions to `tooling_map.mmd`.
- **Dataset hunt & log** (`deep_research/DATASETS_LOG.md`) — held vs candidate, by industry + uplift
  (treatment) sets + cross-paper commons + a prioritized add-list. **Key find:** the **Dunnhumby
  "Complete Journey" set already on disk carries household campaign/coupon treatment**
  (`campaign_table.csv`, `coupon_redempt.csv`, `causal_data.csv`) — a real treatment variable in hand
  for Gear 2. `sklift.datasets.fetch_*` gives one-call Hillstrom/Criteo/Lenta/X5/MegaFon.
- **Tracker extended to causal ML** — added `causal_ml_uplift` + `causal_ml_churn` keyword categories
  to `config/categories.yaml` (applied-scoped so the HTE firehose can't flood); YAML validated.
- **Coverage verdict** (ACTION_BOARD §5): re-checked the expanded 3,043-paper corpus + new Tier-A/B
  finds (Xie 2020/2022, Bauer 2021, Bachmann 2021, Dew 2018, Jasek 2018/19, …). **None evaluate
  BTYD-vs-ML by calibration → the novelty claim still holds.** Xie is point-accuracy + NN-estimation
  (which our amortized-inference contribution already covers). Remaining before submission is a
  **bounded** Related-Work sweep (~8–10 should-cite comparators), not more research.
- **Manuscript v2.0.11 → v2.0.12 (the bounded sweep, done).** Folded **9 DOI-verified comparators**
  from the genealogy corpus into Related Work — Xie & Huang (2020) Pareto/NBD-vs-NN, Xie (2022) NN
  estimation (noted as subsumed by our amortized inference), Bauer & Jannach (2021) seq2seq CLV, Jasek
  et al. (2018, 2019) probabilistic-CLV comparisons, Chou et al. (2022) BTYD-ML repurchase hybrid, Zhou
  et al. (2024) cross-domain CLV, Bogaert & Delaere (2023) churn ensembles, Kiyakoglu & Aydin (2024)
  individual-level assessment. All point-error/accuracy → **novelty claim unchanged and now corroborated
  on the historical corpus** (added a clause to "The gap, systematically"; 2 new rows in `tab:related`).
  Bib entries added to `refs_phase2.bib`. **F8 closed as unachievable:** an explicit limitation now
  states no Indian/emerging-market customer-level non-contractual dataset could be sourced (Data section
  + Limitations), recorded as an unmet data goal for future revisiting. Recompiles clean via `latexmk`
  (51 pp, 0 undefined refs; all 9 new keys resolved in the .bbl).
- **Gear 2 §7 resolved + Stage-A DGP built.** Decisions locked (GEAR2_ROADMAP §7): test *combinations*
  via a **smart factorial** (full-cross target×structure×assignment = 12 DGP families; OFAT-sweep δ/N;
  3 outcomes computed jointly; every estimator × both libraries, pick better per task; venue last).
  **Built `src/simulate_intervention.py`** — the parameterised intervention DGP with **analytic
  ground-truth CATE** (count/retention/CLV) + noisy factual outcomes. Validated: confounded assignment
  reproduces naive bias (0.93 vs true 0.21), and the sleeping-dogs structure yields a visible ~19%
  negative-CATE segment (ATE flips negative) — the regime where uplift beats propensity/value targeting.
  Weekly-tracker triage workflow recorded in memory (`weekly-tracker-check`).
- **Gear 2 Stage-A benchmark run + logged.** Built `src/run_uplift_study.py` (parallel, LightGBM base
  learners — JIT is moot, the compute is in compiled econml/causalml/sklearn) and ran the full smart
  factorial: **480 cells (12 families × δ{.2,.35,.5,.65} × 10 seeds) × up to 8 methods → 4,320+
  estimator-evaluations** in `results/gear2_uplift_summary.csv`; results log
  `deep_research/GEAR2_STAGE_A_RESULTS.md`. **Findings:** (1) *prediction ≠ decision* — value-targeting
  captures ~0.99 of oracle when effects align with value but **−58× oracle under sleeping dogs**, where
  causal uplift degrades gracefully (CausalForest best black-box, policy −12); (2) **library bake-off** —
  econml ≡ causalml on matched learners, so pick by feature (CausalForest/policy-trees/inference →
  econml); (3) **calibration lens works** — CausalForest intervals overconfident (coverage 0.81 vs 0.90,
  worse under confounding). Added the two novelty estimators (`src/uplift_estimators_ext.py`):
  ⭐ **structural BTYD-CATE** (parametric, competitive/better ranking, strong in sleeping-dogs) and
  ⭐ **conformal-ITE** (restores valid coverage 0.96, the calibration repair). 8-estimator δ-sweep re-run
  in progress to finalize their aggregates.
- **Gear 2 Stage A COMPLETE + Stage B started.** Finalized the 8-estimator × 480-cell factorial plus
  follow-ups (`src/run_uplift_extras.py`): high-tree coverage confirms CausalForest is **genuinely
  overconfident (0.80 even @1200 trees, worse under confounding)** — not a few-tree artefact — while
  conformal-ITE holds **0.96** (calibration↔sharpness frontier: conformal regret ~5× CausalForest's);
  RFM-vs-BTYD-state ablation shows **BTYD-state features immaterial** (RFM already sufficient — echoes
  Gear 1). Three-tool regime map recorded. **Stage B — Dunnhumby** (`src/run_uplift_dunnhumby.py`):
  real retailer campaign treatment (2,500 households, pre-treatment RFM → campaign exposure → post
  spend), evaluated by **doubly-robust policy value** (observational/confounded). **Uplift-targeting
  beats value-targeting ~4× on incremental value** (+237 vs +62 vs random +181) — value-targeting picks
  sure-things; the synthetic lesson reproduces in the wild. Full log:
  `deep_research/GEAR2_STAGE_A_RESULTS.md` §4.
- **Stage B — Hillstrom done** (`src/run_uplift_hillstrom.py`, via `scikit-uplift`): 64k-customer
  **randomized** email trial, so **Qini is valid**. Uplift-targeting beats value-targeting **~2× on
  Qini AUC** (X-learner 0.024 / CausalForest 0.020 vs value 0.012; random ≈0). **Both** real datasets —
  observational (Dunnhumby/DR) and randomized (Hillstrom/Qini) — confirm the synthetic ordering
  **uplift > value > random**. X5 RetailHero is login-walled (manual download, user action). Stage B's
  auto-fetchable portion is complete.

### 2026-09-20
- **Field genealogy + historical citation tree (origins → present).** Built the field's
  historical backbone that the 2023+ living tracker sat on top of but never contained.
  - **Origin narrative** `deep_research/FIELD_GENEALOGY.md` — traces the two lineages
    ("churn" as a 1990s telecom/contractual coinage vs. the "customer death" / latent-
    attrition lineage that is our field), from Ehrenberg's 1959 NBD → Schmittlein–Morrison–
    Colombo 1987 (the founding Pareto/NBD paper) → Reinartz–Kumar 2000 (names "noncontractual")
    → BG/NBD, Pareto/GGG, BG/BB → the ML turn → the calibration frontier. Includes a lineage
    diagram and a coverage table.
  - **Industries map** `deep_research/INDUSTRIES_NONCONTRACTUAL.md` — 26 settings across 7
    groups, keyed on the *observability of dropout* (retail/FMCG/e-commerce/CPG, hospitality,
    mobility/platforms, gaming/media, financial/B2B, non-profit donors), with the contractual
    boundary (telecom/SaaS/insurance) marked as the *other* world.
  - **Citation tree** — a broad ~1000+ pull (per the "one corpus, broad raw" decision):
    **3,043 papers / 20,457 edges spanning 1959→2026**, seeds = the field's origins +
    everything the manuscript cites (38 seeds), expanded backward references (depth 2,
    relevance-gated) + forward citations of the seeds. Built on **Crossref + OpenCitations**
    (OpenAlex's keyless daily IP budget is exhausted and its DOI path is budget-blocked;
    seed resolution picks the *canonical* version, not preprint/report clones).
  - **Unified corpus** — tracker floor lowered `2023-01-01 → 1959-01-01`; the tree ingested
    into `tracker.db` (`source='genealogy'`, new `citation_edges` table). DB now **3,223
    papers, 1825–2026**. Two GUI buckets registered (`foundations`, `genealogy`);
    `tools/curate.py` patched to **never auto-hide** genealogy papers.
  - **Triage funnel (the sifting/QC answer)** — every paper scored on independent signals
    (keyword relevance, seed-connectivity, in-corpus citation degree, cross-source
    corroboration, global citations, recency) → tiers **A=127 (read) · B=694 (scan) ·
    C=230 (reference) · D=1,992 (tools/off-topic)**; QC flags 104 duplicate/preprint pairs +
    5 orphans. Tiers written to the DB; Tier-A also a `core_reading` GUI bucket. Outputs:
    `data/out/genealogy_triage.csv`, `deep_research/CORE_READING_LIST.md`.
  - **Historical progression table** `deep_research/HISTORICAL_PROGRESSION.md` — 108-row
    spine, year-by-year, with each paper's **forward descendants** (in-corpus citers) — how
    each idea progresses forward.
  - **Reproducible pipeline** `research-paper-tracker/tools/genealogy/` (`1_build_tree` →
    `2_ingest_tree` → `3_triage` → `4_gen_history`) + README documenting sources, seeds,
    the triage signals/tiers, and QC.
  - **First payoff:** the sweep surfaced spine papers absent from the manuscript corpus —
    Anscombe (1950, NBD sampling theory), Guadagni & Little (1983), Dew (2018), Bachmann
    et al. (2021), and **Xie (2020) "Pareto/NBD versus neural network"** (a direct BTYD-vs-ML
    comparison to screen against the novelty claim — verify whether its "calibration" is the
    estimation window or probability calibration).

### 2026-09-01
- **Repo cleanup + organization.** Tidied the working tree without touching any tracked source or
  deleting untracked data. Removed regenerable build artifacts (all `__pycache__/`; the LaTeX
  `.aux/.bbl/.blg/.fdb_latexmk/.fls/.log/.out` cruft in the gitignored `paper/`, keeping `.tex/.pdf`).
  Cleared the root of loose files into logical homes: presentation/first-review materials
  (`First_Review_PPT_bundle.zip`, `PPT_BUILD_GUIDE.md`, `PPT_QA_EXPLAINER.md`, the rubrics `.docx`)
  → new `first_review/`; the two manuscript notes (`manuscript_phase2_audit.md`,
  `manuscript_phase2_review_notes.md`) → `deep_research/`; the 49 MB `references.zip` backup →
  new `archive/` (now gitignored). Root now holds only standard project files.
- **Explainer Q&A docs — answering the doubts `.txt` files → `deep_research/explainers/`.** New
  plain-English, jargon-defined-on-first-use answer docs in the house `PPT_QA_EXPLAINER.md` style,
  one per doubts file: `01_why_paretonbd_is_hard_and_bgnbd_is_easy.md` (Pareto/NBD difficulty,
  difficult likelihood, Gauss hypergeometric functions, closed-form expressions, the BG/NBD thesis
  unpacked; from `doubts_to_be_clarified.txt`); `02_simon2025_abstract_quote_by_quote.md` (every
  flagged Simon-2025 abstract/intro quote, incl. *why timing is "too large to use"* and *should we add
  a fifth forecast?*; from `section_questions.txt`); `03_four_forecasts_and_active_customer.md` (the
  four targets + the unobservable-`P(alive)` → validatable-`x*>0` active-customer redefinition; from
  `goals_and_gaps.txt`); `04_key_terms_glossary.md` (~60-term glossary: definition + plain English +
  example + diagrams, grouped by paper section; from `key_terms.txt`); plus a `README.md` index mapping
  each doubts file to its answer doc. All grounded in the existing deep-dives (Simon 2025, Fader 2005).

### 2026-08-11
- **Deep-dive series — one structured doc per key paper.** Extended the Ulrich-style deep-dive treatment
  (what it does · novelty · how it differs from our paper · how we use it · verdict, each with a
  compare/contrast table and clean LaTeX math) to every paper we position against, saved separately:
  `simon2025_deep_dive.md` (our source paper — we adopt her 4 tasks, replace point-error with calibration,
  overturn timing+cost), `valendin2022_deep_dive.md` (closest ML-vs-BTYD benchmark; its RNN + seasonality
  strength = our limitation), `wang2019_deep_dive.md` (ZILN value comparator; decile-charts ⚠️, not
  distributional), `platzer2016_deep_dive.md` (Pareto/GGG timing repair), `fader2005_deep_dive.md` (BG/NBD
  variant; we answer their rate–dropout open question), `manzoor2024_deep_dive.md` + `imani2025_deep_dive.md`
  (the two field reviews; profit/drift but no calibration, no BTYD). Indexed in `deep_dive.md` (new
  "Deep-dive series" section) and pointed to from `LITERATURE_MATRIX.md` §2. Tool papers stay in
  `corpus_critique.md` §4 (methods we use); peripheral CLV/churn papers in §2–3.
- **Ulrich (2026) full deep-dive → `deep_research/ulrich_deep_dive.md` + v2.0.11.** Section-by-section
  read of all 39 pp (framework/partial-ID, audit method, all empirical results, managerial operating
  system) with a precise map of our five cite sites vs his claims. Two sharpenings landed in §churn:
  (a) our finite-horizon target sits on the *well-identified* part of the model — his §4.3 "dial" shows
  all six specifications agree on $N_{18}\in[2433,3047]$ while $N_\infty$ spans **7.6×** [3654, 27734],
  entirely in the unidentifiable count; (b) our new CORP reliability figure uses the *same*
  reliability-diagram standard (Dimitriadis–Gneiting–Jordan 2021) he adopts. Verdict reinforced:
  complement, not competitor. Memory [[ulrich-dead-reckoning]] updated. Springer clean (49 pp).
- **Tracker: persistent checks + filter-out-once-checked fixed.** Audited the tracker's persistence and
  filtering. Persistence of read/starred/hidden works (verified round-trip through `store.set_state` →
  `data.snapshot`), and the `seen` table correctly prevents re-surfacing. Two real gaps fixed:
  - **`tools/curate.py` now respects manual keeps.** `classify()` never saw the `starred` flag, so
    `curate.py --apply` could auto-hide a paper the user had explicitly starred (kept) — undoing a
    manual check. Now a starred paper is a persistent "keep" (`reason=user_kept`) and is never
    auto-hidden. Precedence: already-hidden > manual keep > auto-classify.
  - **`gui/page.py`: the category badge now counts papers still TO REVIEW** (not hidden *and* not yet
    read), so checking a paper visibly drops it out of the queue; the badge updates live on each tick
    (`renderCats()` in the read handler). "Filter out once checked" is now real, not just a greyed row.
- **Tracker mining: 73 kept papers cross-checked against the bibliography → v2.0.10.** Mined the
  research-paper-tracker's 73 kept papers for must-cites (the explicit ACTION_BOARD Phase-3 item).
  Result persisted to `research-paper-tracker/data/out/cite_triage.csv` (each kept paper × cited? ×
  calib-flag × btyd-flag × verdict): **0 must-cites, 0 calibration papers** other than Ulrich (already
  cited) — novelty confirmed against the tracker too. 68 are recent applications/low-tier reviews; 3
  already cited; 2 optional. Added the one genuinely-relevant parallel-work cite it surfaced —
  `lin2026` (Lin et al. 2026, two-stage Hurdle-GBM for zero-inflated CLV, Applied Sciences 16(13):6550),
  next to our own Hurdle-GBM (§ml). Springer clean (49 pp, 48 refs, 0 undefined).
- **CORP reliability diagrams for churn → v2.0.9.** Implemented the reliability-diagram standard used by
  Ulrich — the isotonic/PAV method of Dimitriadis, Gneiting & Jordan (2021, PNAS; `dimitriadis2021`
  added). `churn.py` gained a `return_curves` flag so `compare_churn` can emit per-customer P(active);
  new `src/make_reliability_data.py` pools those over four held-out splits for four contrasting cohorts
  and fits the CORP (PAV) curve; `make_phase2_inspiration_figures.py:fig_reliability()` draws the 2×2
  fit/break panel (`fig:reliability`, §churn). The picture matches the thesis: BTYD hugs the diagonal on
  Simulated/Grocery (ECE 0.011/0.032) and departs badly on Online Retail~II (0.177, over-stating
  activeness) / Dunnhumby, while the distribution-free ML classifier stays close. Springer recompiles
  clean (49 pp, 47 cited refs, 0 undefined). This closes the "one genuine methodology upgrade" the
  corpus critique had flagged for a future revision.
- **OpenAlex live monitor + Ulrich-bibliography mining → v2.0.8.** Built
  `deep_research/openalex_monitor.py` (self-contained forward-citation + topical sweep) and ran it: of
  ~90 works citing our six seeds (2023+), **0 evaluate BTYD-vs-ML by calibration** — the novelty claim
  now holds against the *live* literature, not just the local library. F8 India still open (only
  contractual SaaS/banking hits). Then mined Ulrich (2026)'s 39-page reference list and added **four
  OpenAlex-verified cites**: `gopalakrishnan2017` (cross-cohort changepoint) and `bachmann2021`
  (time-varying latent attrition) — two *structural* non-stationarity models that now ground the
  seasonality future-work in §Limitations; `jerath2011` (Pareto/NBD dropout generalization, Related
  Work); `vancalster2019` ("calibration = the Achilles heel of predictive analytics", intro
  motivation). Springer recompiles clean (48 pp, 0 undefined). Trackers updated (deep_dive §8/§9,
  LITERATURE_MATRIX §1, corpus_critique §6).
- **Corpus deep-dive critique + v2.0.7 fold-in.** Wrote `deep_research/corpus_critique.md` — a
  paper-by-paper critical read of the whole `references/` library (best takeaway / biggest flaw /
  does our paper cover it), with the deepest treatment of Ulrich (2026) and Simon (2025). It surfaced
  seven improvements; folded the safe/high-value ones into the manuscript (v2.0.7):
  - **A2 — answered a 20-year-old open question.** Our dependence-stress result now explicitly settles
    Fader (2005)'s admitted-open question of whether the purchase–dropout correlation is "good or bad":
    over $\rho\in[-0.6,0.6]$ it is immaterial to calibration (§robust).
  - **A1 — Ulrich's partial-identification interval** acknowledged in §churn (attributed to him; our
    finite-horizon target sidesteps it; interval reporting = future work).
  - **A5 — temperature scaling** (Guo 2017) named among the recalibration-map variants.
  - **A4/A6 — two verified bib entries** added (`ganeson2022` JSMS 12(4):57–68; `faderhardie2010`
    Mktg Sci 29(6):1086–1108); Ganeson cited for the per-customer churn window (§churn), discrete-time
    BTYD named in Limitations. Springer recompiles clean (48 pp, 0 undefined).
  - **A3 investigated, deliberately NOT added.** Computed per-cohort regularity ($k=1/\text{CV}^2$; all
    mildly regular except memoryless Dunnhumby) and a static seasonality score — but the static metric
    *contradicts* the paper's rolling-window seasonality result (ORII 0.31 "low" vs the authoritative
    $r=0.93$), so adding it would introduce inconsistent numbers. Chips stay qualitative.
- **Manuscript v2.0.6 — palette overhaul (no pink) + Valendin-style tables.** Per review feedback:
  - **New color scheme, order blue → green → purple → red → grey, pastel-forward, and the red is a
    *true* red (`#C0392B`), never the old salmon/pink `#EE6677`.** Repointed `paper/phase2_palette.tex`
    and **both** figure scripts; regenerated all 22 figures. The 16 data figures were retinted
    (`sed` on `make_phase2_figures.py`); the 6 diagrams were redrawn.
  - **Diagrams fixed** — pastel fills + dark text + generous box sizing so no text leaks outside its
    box; fixed the broken math in the architecture input box (was wrapped mid-`$…$`) and the taxonomy
    footnote that overlapped the RNN box; calibration-map region labels moved into a clear top band.
  - **Valendin-style tables** — the Data table (`tab:data`) gains a pastel *buying-pattern* descriptor
    chip (sparse / dense / seasonal / zero-infl.) beside the solid FITS/BREAKS/CONTROL regime chip;
    results tables `tab:churn`, `tab:seasstruct`, `tab:clv` gain **green-best / red-worst** cell
    highlighting (`colortbl`), after Valendin (2022) Tables 3/6/8. Springer build recompiles clean
    (47 pp, 0 undefined). Delivered the Springer PDF only, as requested.
- **Manuscript v2.0.5 — reproduced the writing-inspiration figure/table types in our own Tol palette.**
  Turned the `writing_inspiration.md` inspiration items into real elements in the paper (all six
  figures via `src/make_phase2_inspiration_figures.py`, same palette as the existing figures), placed
  in all three builds:
  - **`fig:taxonomy`** — landscape of structural vs ML vs bridges, calibration lens as the axis (opens Related Work).
  - **`fig:prisma`** — literature-sourcing funnel from the *real* tracker counts (185 → 73 kept, 0 calibrate).
  - **`fig:churnwindow`** — finite-horizon active/churn window ($P(x^*\!>\!0)=$ Ulrich's $R_H$) in §churn.
  - **`fig:architecture`** — three inference paths (structural / amortized / ML) from one RFM summary.
  - **`fig:lift`** — per-cohort BTYD-vs-ML churn-ECE advantage (blue = BTYD wins, red = ML wins) in Discussion.
  - **`fig:timeline`** — per-customer event strips (Olist sparse → Dunnhumby dense) in §Data.
  - **`tab:related`** — novelty-scoreboard comparison (11 studies × targets × evaluation × calibration;
    only Ulrich ✅ churn-only and this paper ✅ all-four, in palette green).
  - **`tab:covariate`** — RFM vs RFM+demographics null (PIT–KS/CRPS, paired Wilcoxon $p=0.38/0.13$).
  - All three compile clean (Springer 47 pp, modern 39 pp, elegant 45 pp; 0 undefined refs). `writing_inspiration.md`
    §G audit updated: the A/B/E design candidates are now carried through.
- **Manuscript v2.0.4 — three coordinated design builds on one uniform color scheme.** Produced the paper
  in three looks, all sharing the exact **Paul Tol figure palette** (`#4477AA` blue = structure fits,
  `#EE6677` red = structure breaks, grey = control) so document chrome and figures read as one system:
  - `manuscript_phase2.tex` — **Springer** (sn-jnl, sn-basic), the submission build (44 pp).
  - `manuscript_phase2_modern.tex` — **Modern** (Times body, Helvetica blue section headings with a thin
    accent rule, blue links), article class (37 pp).
  - `manuscript_phase2_elegant.tex` — **Elegant** (Palatino, centered blue small-caps headings + rules),
    article class (41 pp).
  - New shared `paper/phase2_palette.tex` defines the palette + a `\dstag` regime-tag macro, `\input` by
    all three preambles.
  - **Writing-inspiration elements folded in** (all three): a **colored per-dataset regime tag** in the
    Data table (Valendin-style; FITS/BREAKS/CONTROL, blue/red per the calibration-map figure), and an
    **Abbreviations + Notation appendix** (Manzoor Table-6 style). Plus the siloed-literatures sentence
    (reviews omit BTYD + calibration) in Related Work.
  - **Fixed the shared-body drift at its root:** `phase2_body_std.tex` (the body the modern/elegant builds
    `\input`) had fallen behind to a pre-v2.0.2 draft. Added `paper/build_shared_body.py`, which
    regenerates it from the canonical Springer source (translating `\botrule`→`\bottomrule`,
    `\bmhead`→`\subsection*`, dropping `\backmatter`). Single source of truth going forward — re-run after
    any Springer edit. All three compile clean (0 undefined refs).

### 2026-08-10
- **Manuscript v2.0.3 — literature fold-in (Phase 4 batch).** Executed the whole
  `deep_research/ACTION_BOARD.md` §3 Phase-4 batch on `paper/manuscript_phase2.tex` +
  `paper/refs_phase2.bib`; recompiles clean (0 undefined refs, 42 pp, up from 41).
  - **Seven verified bib entries added** — every one confirmed against the PDF title page (in
    `references/`) or the version-of-record, no fabrications: `ulrich2026` (arXiv:2607.18623),
    `manzoor2024` (IEEE Access 12:70434–70463, doi 10.1109/ACCESS.2024.3402092), `imani2025`
    (Mach. Learn. Knowl. Extr. 7(3):105, doi 10.3390/make7030105), `verbraken2013` (IEEE TKDE
    25(5):961–973, doi 10.1109/TKDE.2012.50), `decaigny2024` (Decision Support Systems 181:114217,
    doi 10.1016/j.dss.2024.114217), `boukrouh2025` (IJ-AI 14(1):286–297,
    doi 10.11591/ijai.v14.i1.pp286-297), `churnnet2026` (arXiv:2606.00169). Clears the last of the
    `(to add)` items from `writing_inspiration.md` §F.
  - **Ulrich (2026) cited + distinguished** in four places: the §1 "first" claim (scoped to the
    ML comparison and to the value/timing reach), Related Work (BTYD strand, forward-pointing to the
    churn section), the churn section (our finite-horizon `P(x*>0)` = his identified `R_H`; names his
    horizon "category error" and states we sit on its correct side — *partial identification stays
    attributed to him*), and the seasonality/robustness discussion (our per-window conformal warp = the
    lightweight cousin of his dynamic recalibration layer; frozen warp = his "bet that the past persists").
  - **Field surveys + profit lineage:** Manzoor (2024) + Imani (2025) cited in Related Work as the
    capstone that the field's own syntheses reach profit but stop before calibration; Verbraken (2013)
    EMP/MPC lineage added to the §profit motivation (with Manzoor). ChurnNet (2026) added to the
    non-contractual churn strand (conventional ensembles still beat elaborate deep models — echoes our thesis).
  - **Explainability limitations paragraph** (Manzoor Gap 5): positions structural interpretability +
    Conformalized BTYD as the answer to the performance–interpretability tradeoff, and names
    SHAP-/segmented-interpretability attribution of the distribution-free learner as self-contained
    future work (De Caigny 2024, Boukrouh 2025).
  - Version stamped 2.0.2 → 2.0.3 (source-of-truth header comment + visible draft stamp).
- **Literature deep-read completed — novelty defense confirmed.** Read the remaining candidates and the
  six appendix churn papers (13 PDFs full-text term-scanned via `deep_research/.../scan_lit.py` for
  PIT/CRPS/coverage/ECE/Brier/reliability). **Result: no ML customer-forecasting paper evaluates by
  probability calibration** — the closest, Wang ZILN (2019), uses only qualitative decile charts;
  Valendin (2022)'s 45 "calibration" mentions are all the *estimation-window* sense; Ulrich (2026)
  remains the sole calibration-scoring paper and is BTYD-only. **Killer corroboration:** full-text search
  of both field reviews (Imani 2025 ~240 studies, Manzoor 2024 212 studies) returns **0** hits for
  `Pareto/NBD`/`BTYD`/`Schmittlein`/`Fader` **and 0 for `calibration`** — the churn-ML and CBA/BTYD
  literatures are siloed. Folded that finding into the Related-Work surveys capstone (one sentence). F8
  (India dataset) still open: no India non-contractual transaction dataset in either review bibliography
  (Imani's "India" hits are conference locations). Trackers updated: `LITERATURE_MATRIX.md` §1 scoreboard
  + all Calib? cells, `deep_dive.md` §6/§8, `ACTION_BOARD.md` Phase 3.
- **Research paper tracker — moved into the project, curated, and re-shortcutted.** The
  literature tracker now lives at `research-paper-tracker/` (SQLite `data/tracker.db` = source of
  truth; PyQt6 GUI; OpenAlex + arXiv + Crossref; 4 non-contractual-churn categories). This session:
  - **Findings saved to CSV** — added `tools/curate.py` which snapshots the whole DB to
    `data/out/all_papers.csv` (185 papers) and writes `curation_review.csv` + `funnel_counts.csv`.
  - **Filtered the corpus (for the PRISMA figure):** **185 identified → 73 kept**; 112 excluded
    = 23 prior + **89 newly hidden** (6 non-English, 6 off-topic keyword false positives incl. a
    remote-sensing "RFM-UNet" and a "quantum … CLV" paper, 9 contractual telecom/subscription/OTT/SaaS,
    68 generic RFM+clustering *segmentation*). Reversible: sets `paper_state.hidden=1`, backs up the DB
    (`tracker.db.bak-20260810-230957`) first, audit trail in `removed_papers.csv`; the GUI's
    Show→Hidden + eye button un-hide anything. Per-category kept: ml 44, clv_rfm 28, btyd 9, non_contractual 6.
  - **Fixed the scope leak (keyterms):** `config/categories.yaml` had bare `rfm` in *both* required
    groups of `clv_rfm`, so any RFM paper passed — the source of the segmentation flood. Removed it
    (a clv_rfm paper must now carry a real non-contractual/BTYD/transactional signal) and added a
    shared off-topic `exclude` anchor (remote sensing, quantum, credit scoring, road extraction, …).
    Validated: RFM-UNet now rejected, a real Pareto/NBD paper passes, pure RFM+K-means now fails too.
    Documented the two-stage recall/precision design in the tracker README (also de-finance-ified).
  - **Desktop shortcut refreshed** (`python tools/make_shortcut.py`) — "Paper Tracker.lnk" now points
    at the new folder (`pythonw.exe -m gui`). Daily workflow: Refresh → `curate.py --apply` → skim/star.
- **Created `deep_research/ACTION_BOARD.md` — the single task dashboard.** One doc to open for "what's
  left and how it's progressing," as tables: an at-a-glance phase summary, a done-list, the granular
  action board (Phases 3–6 with Status/Who/Task/link), the two user decisions (F8, venue), and a doc
  map. It's the status/task layer; the detail docs stay the content layer. `ROADMAP.md` now points to it
  up top; memory pointer added. Rolls together this session's Ulrich verdict, Manzoor crosswalk, and
  writing-inspiration items into one go-forward.
- **Deep dive — cross-walked Manzoor et al. (2024) §VI against our gap analysis.** Read §VI (Gap
  Analysis & Recommendations) + Appendix of the TU Dublin review (*A Review on ML Methods for Customer
  Churn Prediction…*, IEEE Access 12). Produced `deep_research/gap_crosswalk_manzoor2024.md` — a large
  synced table mapping their **5 field-level gaps** to our gap IDs. **Verdict:** we patch **4/5** (G2,
  M1–M3, U/V-series), with dataset *recency* (their Gap 1) = our open **F8**; and we **fill a gap the
  review itself omits — probability calibration** (their metric gap stops at profit-awareness / MPC-EMP).
  The one axis they push harder on is **XAI** (their Gap 5), which we answer structurally (Conformalized
  BTYD) rather than with SHAP. Concrete patch surfaced: our **§profit (V2) does not cite the EMP/MPC
  lineage** (Verbraken et al.) — add `verbraken` + `manzoor2024` to `refs_phase2.bib`. Trackers updated
  in `deep_dive.md` / `LITERATURE_MATRIX.md`.
- **Deep dive Stage 0 — read Ulrich (2026) "Dead Reckoning"** (`references/candidates/ulrich_2026_dead_reckoning.pdf`;
  Wharton wp v4, arXiv:2607.18623). The top-priority novelty-risk candidate. **Verdict: complement,
  not competitor — cite + distinguish.** He scores **BTYD aliveness** calibration (CORP reliability /
  Brier / ECE / AUC on an out-of-time (vintage × horizon) grid) and proves the "alive" **count** is
  *partially identified* (`A = lim_{H→∞} R_H`; 7.6× spread across interchangeable specs, 42% from a
  ridge default, 2.4× on CDNOW), with a "category error" (summed P(alive) vs finite-horizon `R_H`)
  accounting for most apparent miscalibration. **But** he explicitly declines the ML horse race (p.27)
  and is churn-only (value + timing out of scope), so our ML-vs-BTYD-across-four-targets claim is
  intact. Three ways it *helps* us: (1) his category error validates our design — our churn study
  already scores the finite-horizon `P(x*>0)` (= his `R_H`) and the manuscript already states his
  identity in words ("the two coincide only as the horizon grows"); (2) his static-map-fails-under-drift
  finding converges with our seasonal-conformal result (independent corroboration); (3) he is a strong,
  authoritative citation for *why* BTYD calibration matters. Full note in
  `deep_research/deep_dive.md` §8; scoreboard updated in `LITERATURE_MATRIX.md` §1.
- **Doc sync.** Reconciled the planning docs to the 2026-08-10 state: `ROADMAP.md` "Current State"
  header refreshed (was 2026-07-29, still listed writing as "what's left") — now records 30/30 gaps
  done + manuscript v2.0.2 drafted & refereed (42 tests) and names the literature deep-read as the live
  workstream with an ordered go-forward; `deep_research/deep_dive.md` and `LITERATURE_MATRIX.md`
  trackers flipped for the Ulrich read (candidates 1/5). See [[docs-directory-convention]].
- **Pending manuscript edits (not yet applied — next session):** add `ulrich2026` to
  `paper/refs_phase2.bib`; cite in Related Work; one distinguishing clause on the §1 "first" claim;
  citation on the churn target (§7.7, our `P(x*>0)` = his `R_H`) and on the seasonality/robustness
  section (our per-window conformal vs his dynamic layer). This lands as manuscript **v2.0.3**.
- **Writing aid — created `deep_research/writing_inspiration.md`.** A curated cross-reference of
  specific figures/tables/structure from the reference library to consult when drafting: Kuleshov
  (2018) calibration plots, Chamberlain (2017) CLV-embedding charts, Cranmer (2020) SBI overview,
  Valendin (2022) RNN figures incl. its **colored per-dataset tag scheme** (flagged as a strong
  adoption candidate for our 7-cohort Data section), Buckinx (2005) predictor/importance tables,
  De Caigny (2024) lit-review table, ChurnNet (2026) hyperparameter table, Boukrouh & Azmani (2025)
  for section flow, Gupta (2006) author bio, Ganeson (2022) churn-window color diagrams. Each mapped to
  its PDF + bib key. Also answered a standing question: the "how many papers screened / how top-N were
  chosen" flowchart is **Imani et al. (2025), Figure 1 (PRISMA Flowchart)** — 837→679→368→240→61.
  - **Expanded (same day)** with review-paper scaffolding (§E): **Manzoor, Qureshi, Kidney & Longo
    (2024)** (ARROW@TU Dublin) Figure 3 (literature-filtering flowchart), Table 6 (abbreviations),
    Table 7 (summary of prior reviews); **Imani et al. (2025)** Figure 12 (taxonomy of churn approaches)
    and Table 1 (conventional-ML summary). Added §F "for our own paper — remember to include": a
    **disclaimer** (data/AI-use/COI/funding), **complete verified references** (clear the `(to add)` bib
    items), and an **appendix** (derivations, diagnostics, grids, abbreviations list). Mirrored into the
    ROADMAP author-side pre-submission step.

### 2026-08-03
- **Deep dive — created `deep_research/LITERATURE_MATRIX.md`** (the synthesis grid `deep_dive.md`
  feeds). Scaffolded with the whole library (~35 substantive papers) grouped by theme; structural
  columns filled, deep-read columns provisional (marked †) or ❓. Features: a **novelty-defense
  scoreboard** built around a **Calib?** column (does each paper evaluate by calibration — the crux of
  our novelty claim), a datasets index (feeds F8), reading-progress + to-chase trackers, priority
  flags, reading-order cross-links, and a mermaid citation-lineage diagram (Ulrich flagged as the
  competitor to check). Linked both ways with `deep_dive.md`.
- **Deep dive — created `deep_research/deep_dive.md`** (living literature monitor). Encodes the
  one-time deep-read plan (Stages 0–4, Ulrich first) **and** an ongoing OpenAlex process to keep the
  paper current until publishing: three query modes (forward `cites:`, reference-mining `cited_by:`,
  topical `search=`) matching `paper-explorer/explorer/openalex.py`, a seed-paper list (Schmittlein,
  Fader, Platzer, Abe, Valendin, Wang, Simon) with DOIs, topical queries (incl. one targeting the F8
  India dataset), triage rules → `references/candidates/`, a monthly + pre-submission cadence, and
  living trackers. Proposes a `deep_research/openalex_monitor.py` to automate the sweep (not built yet).
- **Paper — `manuscript_phase2.tex` revised to v2.0.2** (compiles clean: 0 undefined refs/citations, 41 pp).
  Applied this session's validated work:
  - **§7.12 seasonality rewritten.** Replaced the "a structural seasonal model is the cleaner long-run
    fix" claim (which the full test did *not* support on real data) with the actual scoped result +
    new **Table `tab:seasstruct`**: the structural seasonal rate term halves miscalibration on a
    controlled sim (PIT-KS 0.090→0.030, OOS β removes the bias) but adds nothing on the real cohorts,
    where conformal recalibration alone suffices (Online Retail II 0.082→0.021, β≈0.5). See
    [[seasonality-finding]].
  - **Related work + bib:** added Buckinx & Van den Poel (2005) and Miguéis et al. (2012) — the classic
    non-contractual churn-classification lineage (closes audit §3.4) — to §2 and `refs_phase2.bib`.
  - **Audit fixes:** Table 14 (`tab:mltiming`) caption now explains the split/seed shift vs. Table 13
    (§1.1); §5 clarifies table p-values are raw paired-Wilcoxon unless noted (§2.4); demographic-null
    claim scope-qualified to the one cohort with demographics (§2.3).
  - **Version:** 2.0.1 → 2.0.2 (top-of-file comment + visible draft stamp).
  - **Deferred:** figures untouched — a **uniform color theme across all figures** is flagged for a
    future version, not this one (see [[uniform-figure-theme]]).
- **References — added Phase 2 reading-order companion.** New `references/READING_ORDER_PHASE2.md`:
  a staged (easy→hard) path through the ML / ML-vs-BTYD literature Phase 2 benchmarks against,
  modelled on the existing Phase 1 `READING_ORDER.md` and cross-linked both ways (added a *Sequel*
  pointer to the Phase 1 doc's footer).
  - **Recommended bib additions flagged** (not yet in `paper/refs_phase2.bib`): Buckinx & Van den
    Poel (2005, EJOR — canonical non-contractual ML churn), Migueis et al. (2012, partial churn),
    Colli et al. (2025, systematic review). These fill the Related-Work gap; the phase2 bib currently
    holds the *methods* spine (ZILN, GBM, quantile reg, calibration) but not the churn-ML lineage.
  - **Flagged for verification before citing:** recent web-sourced items (ChurnNet arXiv:2606.00169,
    rolling-window car-wash arXiv:2606.06776, Coolwijk ViT, Jarumaneeroj, Boukrouh & Azmani,
    De Caigny 2024) — IDs/author lists unverified; quarantined in an appendix, not the main list.
  - Relates to open review item **F8** (Indian dataset) — the field-scoping pass also surfaced
    candidate India non-contractual datasets (Kaggle "Ecommerce Customer Churn Analysis and
    Prediction", derived-label Indian e-commerce sets).
- **References — full library reorganised into reading-order subfolders + new papers identified.**
  The user populated `references/` with the actual PDF texts (~30 files, many with publisher/arXiv
  slug names). Identified every one (extracted titles for the opaque ones), renamed to
  `NN_author_year_topic` (NN = reading-order item #), and filed into `phase1/`, `phase2/`,
  `phase2/appendix/`, and `candidates/`. Updated `READING_ORDER.md` (📄 paths → `phase1/`),
  `READING_ORDER_PHASE2.md` (added 📄 paths for items 3–19, de-flagged + identified all six appendix
  case studies, added a "New in the library" section), and `README.md` (rewritten as the folder map).
  - **New papers not previously in the lists** (now in `candidates/`, for the deep dive): ⭐ **Ulrich
    (2026) "Dead Reckoning: Counting Your Customers Who Never Say Goodbye"** (Wharton working draft — a
    direct BTYD successor, non-contractual; potential positioning impact on BOTH phases); Imani et al.
    (2025) and TU Dublin (2024) systematic reviews (concrete stand-ins for the unavailable Colli survey);
    Leoni & Perego (2022) partial-defection MSc thesis; Scientific Reports (2024) ensemble-fusion churn.
  - **Appendix case studies now identified** (were "verify before citing"): De Caigny, De Bock &
    Verboven (2024, DSS); Wachwanakijkul et al. (2024, car-sharing); Boukrouh & Azmani (2025, IJ-AI);
    Coolwijk et al. (2024, ViT); ChurnNet (2026); Mufti et al. (2026, rolling-window). Next phase =
    deep-dive lit review (see plan).
- **Research spike — minimal seasonal extension (review item §2.1 / `sec:robust`).** New standalone
  runner `src/run_seasonal_structural.py`: scales each customer's forecast-window Pareto/NBD rate by a
  single calendar-derived seasonal multiplier (`Poisson(λ·L·m)`), fitted `(λ,μ,τ)` untouched, evaluated
  on the same Online Retail II rolling windows as `run_seasonal_conformal.py`. Findings:
  - Sanity: raw stationary reproduces the paper's bias (r=+0.93 vs +0.94).
  - The full multiplier (m = aggregate seasonal intensity) **over-corrects**: directional bias flips
    +0.93 → −0.78 (oracle −0.76 too), because market-volume seasonality overstates the cohort's
    repeat-rate seasonality (acquisition is in the volume, not the cohort's rate).
  - A **one-parameter damped loading** `m = 1 + β(intensity−1)`, β≈0.58, cuts the calendar-conditional
    bias to **r=+0.16** — beating the per-window conformal residual (+0.43, `tab:seasconf`) that §2.1
    flagged — and improves mean PIT-KS **0.081 → 0.067** (matches the oracle), deployable from the
    calendar shape alone.
  - Caveats before it's paper-ready: β is in-sample on 9 windows here (full model must estimate it
    out-of-sample, ideally from the cohort's own repeat-purchase seasonality); a residual *level* bias
    remains (loaded ratios 0.69–0.90, all <1) that a level/conformal recalibration would close; tested
    only on Online Retail II. Verdict: the structural lever works — worth promoting to a fuller model.
- **Research — FULL seasonal test (follows the minimal spike above).** New `src/run_seasonal_full.py`:
  repeat-purchase seasonal profile (drops acquisition volume), conformal LEVEL-recal stack, and an
  out-of-sample loading β (leave-one-window-out), validated on Online Retail II + Grocery + a
  controlled simulated DGP with KNOWN amplitude (A=0.6). Rigorous baseline added: conformal
  recalibration *alone* (β=0), the bar the structural term must clear. Findings (PIT-KS = the metric):
  - **Controlled sim (ground truth): the structural seasonal term works.** PIT-KS 0.090 → 0.043
    (seasonal) → 0.030 (seasonal+conformal), both beating conformal-alone (0.049); OOS β≈1.25 drives
    the directional bias +0.95 → **+0.02**. Mechanism confirmed where seasonality is the whole story.
  - **Real headline case (Online Retail II): conformal recal ALONE already solves it** —
    PIT-KS 0.082 → **0.021**, *better* than seasonal+conformal (0.026). The structural term does NOT
    add value here because real non-stationarity is only ~half calendar-seasonal (OOS β≈0.50), so a
    pure seasonal multiplier over-corrects (repeat-profile too: r −0.72). 
  - **Grocery (mild): nothing to fix**; seasonal term is a slight, harmless over-fit (0.047→0.052).
  - **Metric caveat:** §7.12's directional-r is fragile once the level is recalibrated (reads high,
    +0.79 on OR-II, on ±0.05 residuals while PIT-KS is 0.021) — report PIT-KS, not r.
  - **Verdict:** the minimal spike's promise was partly a metric artifact. A structural seasonal term
    is real and validated on dominantly-seasonal data, but on the paper's own real cohorts the
    conformal recalibration it ALREADY has is sufficient/better. Recommendation for §7.12: report this
    as a scoped result (built + validated on controlled data; conformal suffices on the real cohorts;
    structure earns its keep only when seasonality dominates) rather than claiming structure is "the
    cleaner fix." Both the minimal (`run_seasonal_structural.py`) and full (`run_seasonal_full.py`)
    runners are kept.
- **Paper — full audit of `manuscript_phase2_review_notes.md` against `manuscript_phase2.tex`**
  (v2.0.1) → written up in `manuscript_phase2_audit.md`. Every numeric claim traced to source and
  **confirmed** (§1.1 timing 5.33/9.50 etc.; §1.2/1.3 PIT-KS 0.169/0.166/0.164 and 0.211/0.207/0.210/
  0.212; §2.1 seasonality r +0.94→+0.43). Resolved the notes' float numbering (their "Table 2" =
  `tab:counts`, the count PIT-KS table my first grep missed; "Section 7.x" = Results subsections).
  Findings that change the fix list: 4.1 (novelty hedge already present; cited as §2 but it's §1) and
  4.2 (garbled `Rb`/`λˆi`/`T*` are PDF-extraction artifacts) need **no** manuscript change; 1.2/1.3 are
  **partly pre-addressed** by the `tab:counts` caption; 3.3 delta is already credited to `[phase1]`.
  Real remaining work: 1.1 footnote, 2.1 seasonality decision, 2.2 Valendin, 2.3/2.4 scope+correction,
  3.4 add Buckinx & Miguéis. These land as the v2.0.2 revision.
- **Manuscripts — introduced version numbers (new convention).** From now, each manuscript carries a
  phase-based semantic version (major = phase: Phase 1 → 1.x.x, Phase 2 → 2.x.x, …), bumped every
  revision pass. Placement is twofold: a `%% Version:` comment at the top of the `.tex` (source of
  truth) and a visible `Draft vX.Y.Z` stamp after `\maketitle`, wrapped in strip-before-submission
  markers. **`paper/manuscript_phase2.tex` stamped at v2.0.1** (next revision → 2.0.2). The `_modern`/
  `_elegant` variants and the Phase 1 manuscript are not yet stamped.
- **References — folder cleanup + reorganization.**
  - **Verified** the three recommended Phase 2 additions and finalized their citations in the reading
    order (no longer provisional): Buckinx & Van den Poel (2005) *EJOR* 164(1):252–268; Miguéis et al.
    (2012) *Expert Systems with Applications* 39(12):11250–11256; Colli et al. (2025, under review).
    Also confirmed **ChurnNet arXiv:2606.00169** resolves to a real preprint (de-flagged); remaining
    web-sourced case studies stay quarantined in the appendix with per-item verification marks.
  - **Renamed** the six local PDFs from publisher slugs to an `author_year_topic` scheme
    (e.g. `s11573-025-01237-8.pdf` → `simon_2025_generalised_comparison.pdf`,
    `Vol.12.No.04.04.pdf` → `ganeson_2022_churn_window.pdf`); updated all 📄 links in
    `READING_ORDER.md` accordingly. Only that file referenced the filenames (ROADMAP / gap-analysis
    cite the DOI, not the file).
  - **Removed** redundant `references.txt` (its two URLs are already items 1–2 of the Phase 1 list).
  - **Added** `references/README.md` — a folder index (which list to read, PDF table, naming
    conventions). Note: the whole `references/` folder is still git-**untracked** (moved in from repo
    root; the root copies show as deleted) — commit when ready.

### 2026-08-02
- **Paper — proofread + refresh pass on `paper/manuscript_phase2.tex` (40 pp).**
  - **Fixed:** the Introduction's Pareto/GGG timing-reduction figure was stale ("a fifth to a third"),
    left over from before the abstract was rescoped. Corrected to "roughly a sixth to a quarter" to
    match the abstract and the actual table numbers (MdAE reductions of 17.6%/23.4%/28.1% on
    Sim-k2/Grocery/Sim-k3 → a sixth–quarter, not a fifth–third).
  - **Verified (no change needed):** the abstract is accurate and current — every headline number
    checked against `results/*_summary.csv` (conformal PIT-KS repairs match exactly: CDNow
    0.056→0.034, Dunnhumby 0.164→0.097, Online Retail II 0.212→0.044, Grocery 0.036→0.036 p=0.978,
    Ta-Feng 0.072→0.027); all four batch-4 referee items (amortized break-even ≈150 fits, covariate
    null on counts & churn, conformal-on-ML table, 50-cohort amortized set) are reflected in the text.
  - Compile is clean: 0 undefined references, 0 undefined citations; PDF rebuilt (40 pp). Remaining
    known cosmetics only (one 6 pt overfull hbox in the decision-rule table; hyperref bookmark-level
    notices). Only open review item is still F8 (Indian dataset, needs sourcing).

### 2026-08-01
- **Paper — referee-review response, batch 4 (40 pp): the remaining follow-ups (F3–F6).** With F8
  (Indian dataset, needs sourcing) the only open item, the full review is now addressed.
  - **F3 amortized break-even** (§cost): training 98s; per-fit saving over MCMC ~0.6s at N=8000 (the
    shared individual augmentation dominates), so break-even ≈150 fits — worthwhile at scale/frequency,
    not for a one-off. Stated honestly rather than oversold.
  - **F4 covariate null → counts & churn** (`run_covariate_targets.py`, §clv): on the count target
    demographics add nothing over RFM (PIT-KS 0.207 vs 0.205, p=0.38), so the null generalises; the
    churn target is degenerate on the demo subset (100% active) and reported as such.
  - **F5 full conformal-on-ML table** (`tab:conformalml`): promoted the M3 spot-check — recalibration
    repairs the parametric Poisson-GBM (Dunnhumby 0.241→0.115) and leaves the distribution-free
    Quantile-GBM untouched. Closes M3.
  - **F6 amortized held-out set 25→50** (`run_amortized_check.py`): TOST still EQUIVALENT (CRPS +0.35%
    [−0.12,+0.82]); refreshed Table 4, the TOST table, §estinv prose, and the figure.
  - Compiles clean; 42 tests pass; variants regenerated. **All review items closed except F8.**
- **Paper — referee-review response, batch 3 (39 pp): follow-up experiments (F1, F2, F7).**
  - **F1 — extend timing to dense cohorts (`run_timing_dense.py`): negative, reported honestly.**
    Pareto/GGG ties/loses on Dunnhumby, Online Retail II, Ta-Feng — estimated regularity is only mild
    (k̂≈1.5; "dense" ≠ "regular"), and Ta-Feng is pathological (likely a short-horizon artifact). Did
    NOT force it into a table; added a one-line qualifier to §timing that the advantage is
    regularity-dependent, which sharpens the claim and pre-empts the exact test.
  - **F2 — stack the repairs (`run_timing_stack.py`): strong positive.** Conformal recalibration of the
    Pareto/GGG wait-time predictive improves MdAE and CRPS on all three cohorts and **rescues CDNow's
    archetypal "too inaccurate to use" case (median error 104→10 weeks)**. Added as §"Stacking the two
    repairs" (`tab:stack`): the model-agnostic repair generalises to the timing target and the two
    repairs are complementary. Together F1+F2 tell a coherent story — the structural fix is limited to
    regular processes, the post-hoc fix is general.
  - **F7 — Cranmer et al. (2020) citation** (verified PNAS 117(48):30055–30062) added to
    `refs_phase2.bib`; §amortized now situates the estimator in the simulation-based-inference paradigm.
  - Compiles clean; 42 tests pass; variants regenerated. (F3–F6 and F8 remain; F8 needs data sourcing.)
- **Paper — referee-review response, batch 2 (38 pp): the sharpest test + the §8→§7 promotions.**
  - **D1, the seasonal-conformal test (the referee's sharpest follow-up).** `src/run_seasonal_conformal.py`
    (`results/seasonal_conformal_summary.csv`), written into §robust as `tab:seasconf`. A genuinely
    nuanced, publishable result confirming *both* readings: rolling the cut-point on Online Retail II,
    the raw seasonal bias (r=+0.94) is **largely repaired by per-window conformal** — the paper's
    procedure, learned on same-season held-out data (r→+0.43, forecast ratios pulled to 0.88–1.05) —
    but a **frozen, calendar-blind warp does nothing** (r stays +0.94). Lesson: recalibration works but
    must be refreshed each period; the residual (r=0.43≠0) motivates a time-aware model as the clean
    long-run fix. Directly answers the "static correction can't track calendar" concern.
  - **C1 profit (V2) promoted §8→§7** (`sec:profit`, `tab:profit`): economics stated (margin M=1,
    break-even c/M) with a sensitivity sweep over three contact costs; the pattern mirrors the
    calibration map (structure's targeting edge is largest where its assumptions hold and the budget is
    tight; the learner/heuristic pull ahead on the dense miscalibrated cohort).
  - **C2 tenure (F3) promoted §8→§7** (`sec:tenure`): geometric estimator named, 95% customer-bootstrap
    CIs added (`_tenure_from_counts` + bootstrap in `run_rolling_study.py`; CDNow 1.76 [1.64,1.82],
    Grocery 2.52 [2.34,2.80]).
  - **B1 (Table-2 discrepancy) resolved:** root cause is that Table 2 scores the 30% held-out test
    split (KS floor ~1/√n reads higher on smaller samples), not a stale pipeline; added a footnote.
  - §8.2 Managerial trimmed to reference the new §7 results instead of asserting raw numbers. Compiles
    clean; 41 tests pass; variants regenerated.
- **Paper — referee-review response, batch 1 (36 pp).** Acted on a detailed referee-style review;
  tracker at `deep_research/referee_review_response.md`. Closed both blockers and all seven smaller
  catches; the larger items (Table-2 reconciliation, §8→§7 promotions, seasonal-conformal test,
  follow-up experiments) are logged and pending.
  - **Blocker A1 (M2 self-contradiction).** Promoted the ML-hazard timing result out of the
    contradictory §8.4 sentence into a new §7.9 subsection + table (`tab:mltiming`, from
    `ml_timing_summary.csv`): Pareto/GGG beats the ML survival model on every regular-purchasing cohort
    (Grocery 3.38 vs 4.21, Sim-k3 3.89 vs 6.07, CDNow 101.9 vs 107.6) — strengthens the timing
    contribution (GGG beats even a purpose-built ML competitor, not just the exponential baseline).
    Rewrote §8.4 to reference the reported result.
  - **Blocker A2 (companion study uncited).** Added a `phase1` working-paper self-citation to
    `refs_phase2.bib` and cited it at both Intro mentions.
  - **E2 (R-hat).** Ran `convergence.py`; added the honest diagnostic to Appendix A — rate params
    converge (R-hat ≤1.02), the dropout (s,β) mix slowly (CDNow R-hat ≤1.09, ESS ≈62, a known
    non-identifiability), but forecast scores are chain-reproducible to MC noise (CRPS 0.384±0.0004).
  - **E4 (Ta-Feng).** Added Ta-Feng to `run_topa_study.py` and `tab:topa` (BTYD 0.53 vs GBM 0.55 —
    within noise; honestly softened the "best on every cohort" prose); noted Olist's exclusion (1.6%
    active → degenerate top decile).
  - **Small catches:** abstract timing reduction rescoped to "a sixth to a quarter" (was "a fifth to a
    third"); Laplace "cheap" reconciled with its Table-14 cost; a BTYD-vs-Pareto/NBD terminology
    definition added to §Models; Table-4 real-cohort seed count noted; eq.-(3) vs posterior-predictive
    P(x*>0) clarified in the churn section.
  - Compiles clean (no undefined refs/citations); 40 tests pass; variants regenerated.
- **Paper — added the Valendin et al. (2022) citation (verified, not fabricated).** Web-verified the
  bibliographic details against two authoritative sources (WU Vienna institutional repository +
  ScienceDirect metadata): Valendin, Reutterer, Platzer & Kalcher, "Customer Base Analysis with
  Recurrent Neural Networks," *Int. J. Research in Marketing* 39(4):988–1018, 2022, DOI
  10.1016/j.ijresmar.2022.02.007. Added the entry to `paper/refs_phase2.bib` and cited it in three
  places: the ML paragraph of Related Work (positioned as the RNN-based CBA flagship reporting
  point-error accuracy gains over Pareto/NBD), the "first" contribution claim (so the prior ML-CBA
  work is named), and Limitations (a recurrent model on the raw event stream is the natural next
  comparator under the calibration lens). Closes the last referee-objection flag; the paper no longer
  omits the field's most prominent ML-for-CBA reference. Compiles clean (35 pp), citation resolves in
  the bibliography.
- **Paper — two new evidence pieces (35 pp): real-data seasonality + explicit Top-A%.** These add
  genuine new evidence with little/no new data, closing the two items previously left as the user's call.
  - **Real-data seasonality** (`src/run_seasonality_real.py`, `results/seasonality_real_summary.csv`,
    `fig_p2_seasonality_real.png`). Moves the headline limitation from simulation-only to demonstrated
    in the wild: rolling the calibration cut-point on Online Retail II (UK gift retailer, Christmas
    peak) so the forecast window sweeps the calendar, the model's forecast ratio (realised/predicted)
    tracks the window's seasonal intensity at **r=+0.93** — busy windows under-forecast (ratio 1.29 in
    the pre-Christmas quarter), quiet windows over-forecast, PIT-KS up to 0.17 in mismatched windows vs
    0.03 when aligned. Grocery (milder) shows r=+0.91. Added a paragraph + figure to §robust.
  - **Explicit Top-A% identification** (`src/run_topa_study.py`, `results/topa_study_summary.csv`).
    Restores Simon's task 3 as its own result (§topa, `tab:topa`). BTYD ranks best-or-tied on every
    cohort and beats the heuristic throughout — and, the useful nuance, **it does so even on the dense
    cohorts where its intervals miscalibrate** (Online Retail II hit 0.60/capture 0.82 despite PIT-KS
    0.21; Dunnhumby 0.71/0.90 despite 0.17). Identification depends on the *ordering*, which the count
    assumption leaves intact even where it corrupts the *intervals* — so a firm can trust BTYD to rank
    and target, and needs the conformal repair only for the intervals.
  - New figure `fig_seasonality_real` in `make_phase2_figures.py`; two smoke tests (40 pass); compiles
    clean; variants regenerated.
- **Referee-defence Tier 1 — TOST equivalence delivered (objection 1).** The methods section promised
  two-one-sided-tests for every "equivalent/immaterial" claim, but the results only showed
  non-significant Wilcoxon — a half-kept promise a careful referee would catch. Now delivered:
  - **`src/tost.py`** computes TOST against pre-declared margins (relative CRPS $\pm5\%$, absolute
    PIT-KS $\pm0.02$; equivalent iff the 90% CI of the paired difference lies inside the margin) for
    all three claims, from per-seed data (`main_results.csv`, `bgnbd_study_raw.csv`, and a new
    `amortized_heldout_raw.csv`). **All three come out EQUIVALENT** (`results/tost_summary.csv`):
    MLE≈MCMC (CRPS −0.33% [−0.65,−0.01]), Pareto/NBD≈BG/NBD (−0.23% [−0.37,−0.09]), Amortized≈MCMC
    (+0.46% [−0.13,+1.05]); PIT-KS within margin for all; every TOST p<0.001.
  - **`src/run_amortized_check.py`** now also saves per-cohort paired values (`amortized_heldout_raw.csv`)
    so the amortized equivalence is reproducible; re-run identically (4000-cohort training, 25 held-out).
  - **Manuscript:** added Table `tab:tost` to §estinv with a lead-in that the equivalences are positive
    (TOST), not absence-of-evidence; cross-referenced from the amortized paragraph and the variant
    section. Compiles clean (33 pp). Smoke test added (`tests/test_phase2.py`, 37 pass).
- **Referee-defence Tier 1/2 — objections 3, 4, 9 closed.** The remaining deferred items are done;
  the full objection list is now addressed except the two flagged as the user's call (real-data
  seasonality / explicit Top-A%, and the Valendin citation).
  - **Objection 3 (info-asymmetry).** Added a fairness paragraph to §ml: the supervised-ML vs
    unsupervised-BTYD asymmetry *favours ML*, yet structure still wins on sparse data (so the finding is
    conservative), and the like-for-like supervised comparison already exists (Conformalized BTYD uses a
    held-out label split too). Framing only — no new run.
  - **Objection 4 (cost implementation-dependence).** Added a single-start MLE route to
    `run_cost_benchmark.py` and re-ran. Result *strengthens* the claim: even single-start MLE (9.2 s at
    N=8000) is slower than MCMC (2.6 s) because Nelder-Mead on the hypergeometric likelihood is
    intrinsically costly — so both MLE variants and Laplace are dominated, not just the hardened one.
    Updated `tab:cost` (two MLE rows), the prose (18.8 s multistart / 9.2 s single-start), the caption,
    and the figure; kept the honest caveat that a compiled/gradient optimiser would be faster and the
    robust claim is only "MCMC is not the costly route."
  - **Objection 9 (ML under-tuning).** New `src/run_ml_tuning.py`: across shallow/default/deep/slow GBM
    settings the PIT-KS moves by ≤0.017, far less than the BTYD-vs-ML gap — on Online Retail II every
    Quantile-GBM setting is 0.030–0.045 vs BTYD 0.210; on Simulated every setting stays above BTYD 0.027.
    Verdict is tuning-invariant. Added a note to §mechanism (`results/ml_tuning_summary.csv`).
  - Manuscript 34 pp, compiles clean; two smoke tests added (`tests/test_phase2.py`, 38 pass); variants
    regenerated.
- **Paper — referee-objection review + low-effort defence pass (33 pp).** Reviewed the manuscript as a
  hostile-but-fair referee and catalogued the likely objections in three tiers (Tier 1, decisive:
  equivalence claims need TOST not non-significance; density confound across six heterogeneous cohorts;
  supervised-ML vs unsupervised-BTYD information asymmetry; cost result is implementation-dependent.
  Tier 2: multiple comparisons; novelty vs the Phase-1 companion + "first" claims; "variant immaterial"
  near-circular; conformal not algorithmically novel; ML under-tuned; single simulated DGP. Tier 3:
  PIT-KS threshold; window choice; Olist degeneracy; single spend model; scope/depth).
  - **Executed the low-effort defences** (framing that marshals existing results at the point of claim;
    no new experiments):
    - **Identification strategy made explicit** in §mechanism (objection 2): the causal claim rests on
      the simulation (varies the assumption, nothing else) and the mechanism test (holds data fixed,
      varies only the forecaster's distributional assumption); the six-cohort activity gradient
      *corroborates* rather than establishes.
    - **"First" claim rescoped** to attach the novelty to the *calibration lens* (vs point error), with
      prior ML-vs-BTYD point-error work cited (`chamberlain2017`, `wang2019`); the Phase-1 delineation
      was already strong (companion varied the estimator; this paper varies the model + adds dimensions).
    - **"Variant immaterial" reframed** (objection 7) as a falsifiable consistency check: variants
      *sharing* the count assumption calibrate alike, and Pareto/GGG (which changes it) is the predicted
      exception — not a near-tautology.
    - **Conformal contribution repositioned** (objection 8): the map is standard (`kuleshov2018`); the
      contribution is the diagnosis of *when* to recalibrate + the finding it repairs BTYD and ML alike.
    - **Pointers added at point of claim**: the simulated control is one draw of a broader grid
      (objection 10); the calibrated/broken split uses the bootstrap-adjusted PIT-KS null (objection 11);
      Holm-Bonferroni leaves the headline effects significant while equivalence claims don't rely on it
      (objection 5); window choice is robust per the rolling walk-forward (objection 12).
  - **Deferred (Tier 1/2, need new work):** port TOST to the equivalence tables (the methods already
    promise it — results must show it); an info-asymmetry robustness check; a standard-tool cost
    benchmark; an ML hyperparameter-sensitivity check. **Flagged for the user:** Valendin et al. (2022,
    IJRM) — the RNN customer-base paper — is missing from Related Work; its absence is itself a likely
    objection, but I did not add a bib entry unilaterally (verify details first).
  - Recompiles clean (no undefined refs/citations); variants regenerated.
- **Paper — folded the reconciliation findings into the Phase-2 manuscript** (`paper/manuscript_phase2.tex`;
  the `paper/` tree is git-ignored, so this is noted here but not bundled). Compiles clean via `latexmk`
  (**29 pp**, up from 27; no undefined refs/citations; the four new labels resolve). Additions, all with
  exact numbers from `results/*_summary.csv`:
  - **New §"The cost of a calibrated forecast"** (gap V3): the cost–accuracy frontier
    (`fig_p2_cost.png` + a Pareto table). Headline: at N=8000 the Gibbs MCMC (2.6s) is ~6× faster than
    the hardened multistart MLE (16.4s) and wins CRPS, so MLE-plug-in and Laplace are *dominated* —
    refutes Simon's "MCMC is expensive." Honestly caveated as implementation wall-clock.
  - **New §"Robustness of the diagnosis"** (gaps D1, G4, D3, F1, D2): a four-axis stress table
    converting the old "non-stationarity/dependence remain open" limitation into results — robust to
    high frequency / N→50k, to λ–μ dependence, to 30% transaction loss, and across rolling cut-points;
    **breaks only under seasonality** (PIT-KS 0.02→0.12), now stated as the one axis the count
    assumption can't absorb.
  - **Strengthened §"…invariant to the estimation method"** (gaps E1, E4, E5, T3, F2): extended from
    3 to **five estimation routes** (added HMC + Laplace) plus a prior-sensitivity table (E5) and the
    noise-floor argument (T3: the estimable share of error is ≈0) and the aggregation result (F2).
  - **Managerial** gained the profit result (V2: 88% vs 66% of oracle on-turf); **abstract**,
    **conclusion**, and **limitations** updated for the cost frontier and the seasonality boundary;
    the ML-hazard timing result (M2: GGG still wins) added to future work.
  - `src/make_phase2_variants.py` re-run so `phase2_body_std.tex` + the elegant/modern wrappers stay
    in sync with the updated body.
  - **Second folding pass (31 pp).** Softened the cost-frontier claim to the robust version —
    lead with "MCMC is on the frontier / not the expensive option," with the "MLE/Laplace dominated"
    observation demoted to an implementation-specific parenthetical (abstract, §cost, conclusion,
    table caption). Folded the remaining gaps: **new Appendix "The zero-inflation asymmetry and the
    estimation noise floor"** (T1 median-vs-mean derivation + T3 decomposition table, cross-linked
    from §estinv); **F3** segment-tenure into Managerial (top-decile tenure ≈2 quarters); **F4**
    active-customer definition sensitivity into the churn section (P(alive) over-counts by ~12 pts);
    **G5** CLV discounting into the monetary section (rescales value, doesn't reshuffle Top-A%);
    **M3** conformal-on-ML into Repair I (same recalibration repairs the parametric ML forecaster).
    Recompiles clean; variants regenerated. Every catalogued finding is now represented in the paper.
  - **Third pass — figures + consistency (32 pp).** Added two figures to `src/make_phase2_figures.py`
    and the manuscript: `fig_p2_robustness.png` (PIT-KS vs normalised stress intensity — seasonality
    breaks out of the well-calibrated band while dependence stays flat and censoring degrades
    gracefully) and `fig_p2_noisefloor.png` (stacked CRPS decomposition showing the estimation-fixable
    share is ~0). **Consistency pass:** verified every manuscript table and prose number against the
    current `results/*_summary.csv` (conformal, CLV, churn, timing, amortized, BG/NBD, count-map all
    match exactly — the Step 1–11 tables were never stale because Tier 1–3 only *added* CSVs); fixed
    the now-stale "three estimation routes" phrasings to five (intro, §estinv, discussion, conclusion,
    abstract) and corrected the Laplace-agreement figures to the exact three-route spread. No undefined
    refs; no severe overfull boxes.
- **Tier 3 gap-closure — the five frontier gaps + the three previously-parked gaps are now complete**
  (`F1, F2, F3, M2, E1` and, un-parked at the user's request, `G4, D2, D3`). **This closes the entire
  reconciliation: 30 of 30 gaps done** (26 original + 4 surfaced; the 3 parked ones are now un-parked
  and done). Each ships code + a result + a smoke test (`tests/test_phase2.py`, 36 pass).
  - **E1 — HMC/NUTS sampler.** `src/hmc.py`: a self-contained Hamiltonian Monte Carlo sampler on the
    4-D *marginal* Pareto/NBD log-posterior (closed-form likelihood + numerical gradient), a genuinely
    different kernel from Abe's Gibbs. **Gibbs ≈ HMC** on population posterior and calibration
    (Simulated CRPS 0.406/0.404, CDNow 0.385/0.385; acceptance 0.72–0.84) — the estimation-agnostic
    result is not specific to one sampler. Fourth estimation route after MLE, amortized, Laplace.
  - **F1 — rolling / walk-forward.** `src/run_rolling_study.py` (`results/rolling_summary.csv`).
    Refitting at multiple calibration cut-points: CRPS improves with more data, but the **MCMC-vs-MLE
    CRPS gap is ±0.001 and PIT-KS is stable at every cut-point** (CDNow 0.025±0.006, Grocery
    0.036±0.016) — the estimator-null and calibration are stable over time, not an artefact of one split.
  - **F2 — individual-vs-cohort decomposition.** `src/run_aggregation_study.py`
    (`results/aggregation_summary.csv`). Group-total nMAE vs random-group size k: **MCMC ≈ MLE at every
    aggregation level** (within 0.004 from k=1 to k=100), while **model ≫ heuristic persists at all
    scales** because the heuristic carries a bias floor that does not average out (Simulated: parametric
    0.58→0.12 as k:1→100; heuristic stuck at ~0.81). Answers "how much pooling before method choice
    stops mattering": MCMC-vs-MLE never mattered; model-vs-heuristic always does.
  - **F3 — segment-transition / tenure.** `src/run_rolling_study.py`
    (`results/segment_tenure_summary.csv`). Top-10% membership framed as a tenure process over
    consecutive 13-week windows: retention 0.43 (CDNow) / 0.60 (Grocery) → expected tenure **1.8 / 2.5
    quarters** (≈23 / 33 weeks) — a segment-tenure forecast the classical pipeline never produces.
  - **M2 — ML survival/hazard for timing.** `src/run_ml_timing_study.py`
    (`results/ml_timing_summary.csv`). A discrete-time hazard model (pooled classifier on time-expanded
    person-period data) vs Pareto/NBD vs Pareto/GGG on the timing task, common split. **Pareto/GGG still
    wins timing** on the regular-purchasing regimes (Sim-k3 MdAE 3.89 vs ML 6.07; Grocery 3.38 vs 4.21;
    CDNow 101.9 vs 107.6); PNBD wins only when the DGP is truly memoryless (Sim-k1); the ML hazard leads
    only at moderate regularity (Sim-k2). Structure beats ML on timing — reinforces the Extension-B fix.
  - **G4 — independence stress test (un-parked).** `src/run_dependence_stress.py`
    (`results/dependence_stress_summary.csv`). Fit the independence-assuming classical model to data
    with correlated (log λ, log μ): **robust** — PIT-KS 0.022–0.029 and cov95 ~0.98 across ρ ∈ [−0.6,+0.6]
    (control ρ=0: 0.022). λ–μ dependence, when wrongly ignored, does not harm calibration.
  - **D2 — non-stationarity / seasonality (un-parked).** `src/run_seasonality_stress.py`
    (`results/seasonality_stress_summary.csv`). Inject a seasonal multiplier (1+A·sin(2πt/52)), fit the
    stationary model: **this one bites** — PIT-KS 0.024→0.118 and cov95 0.98→0.92 as A:0→1. **The one
    misspecification axis that breaks calibration**, sharpening "remarkably robust" into: robust to
    heterogeneity misspecification (dependence, regularity, mixtures), *not* to temporal non-stationarity.
  - **D3 — censoring / data-quality (un-parked).** `src/run_censoring_stress.py`
    (`results/censoring_stress_summary.csv`). Drop a fraction of repeat calibration transactions
    (acquisitions kept): **graceful degradation** — a predictable downward rate bias (CDNow E[λ]
    0.052→0.037 at 30% drop) and only mild calibration loss (PIT-KS 0.053→0.095, cov95 stays ≥0.95).
    The model tolerates realistic missingness.
- **Tier 2 gap-closure — the six cheap-open gaps are now complete** (`V3, V2, F4, E5, G5, U3`; see
  `deep_research/pareto_nbd_extension_gap_analysis.md` §3.0). Each ships code + a result + a smoke
  test (`tests/test_phase2.py`, 29 pass). Two of the results are genuinely new contributions; the
  rest reinforce the thesis.
  - **V3 — compute-cost table + Pareto frontier.** `src/run_cost_benchmark.py`
    (`results/cost_benchmark_summary.csv`, `results/figures/fig_cost_frontier.png`). Fit+predict
    wall-clock across N=500–8000 for every route, paired with CRPS. **Overturns Simon's "MCMC is
    expensive" assumption:** at N=8000 the vectorised Gibbs MCMC (2.6s) is ~6× *faster* than the
    robustness-hardened multistart MLE plug-in (16.4s) **and** wins on CRPS — MLE-plugin and Laplace
    are Pareto-**dominated**; the frontier is heuristic → PoissonGBM → Amortized → MCMC. The
    analysis's Contribution #1, delivered.
  - **V2 — profit-linked decision layer.** `src/run_profit_study.py`
    (`results/profit_study_summary.csv`). A contact policy (target customers whose M·E[x*] ≥ c) and
    a Top-10% policy, scored as % of oracle profit. Model-based targeting beats the heuristic on
    BTYD's home turf and standard retail (Simulated 88% vs 66% at c=1.0; CDNow 57% vs 49%), while on
    the miscalibrated Online Retail II the heuristic/GBM catch up or win (72–76% vs BTYD 60%) — the
    profit-space analog of the calibration finding. Top-10% value capture: BTYD best or tied on 3/4.
  - **F4 — active-customer definition sensitivity.** `src/run_active_def_study.py`
    (`results/active_def_summary.csv`). Quantifies Simon's own redefinition argument on simulated
    data where both definitions are observable: the classical P(alive) labels 27% "active", but
    **~12 points of those (at a 13-week horizon) never purchase in the window** — the customers
    P(alive) mislabels. The gap shrinks with horizon (11.9%→7.6% as h: 13→52) as the two definitions
    converge; both are well-calibrated by the model (ECE ~0.02).
  - **E5 — prior sensitivity.** `src/run_prior_sensitivity.py`
    (`results/prior_sensitivity_summary.csv`). Re-fit under vague / informative / very-diffuse
    priors: the population posterior and forecast calibration are **essentially invariant** (across
    priors, E[λ] range ≤0.001, CRPS range ≤0.001, PIT-KS range ≤0.003 on both Simulated and CDNow).
    The MCMC ≈ MLE null is **not** a convenient-prior artefact — the likelihood dominates at
    realistic N. Closes the standard Bayesian-reviewer objection.
  - **G5 — CLV discounting.** `src/run_clv_discount.py` (`results/clv_discount_summary.csv`). Proper
    *per-customer* discounting (expected factor (1−e^{−δL})/(δL) over each customer's alive-overlap L,
    vs the old flat exp(−δ) that cannot reshuffle anything): discounting **rescales** CLV (2–28%
    shrinkage over the rate/horizon sweep) but **barely reorders** it — Top-10% overlap 99.8–100%,
    Spearman rank corr 1.0000 everywhere. Discounting reshuffles the Top-A% only for long/multi-period
    horizons, not within a single finite window; the flat-factor simplification was harmless for
    ranking.
  - **U3 — PIT-KL vs PIT-KS reconciliation.** Documented in `docs/theory_variance_decomposition.md`:
    the shipped KS statistic is deliberate — binning-free, has a known testable null (pairs with the
    Lilliefors bootstrap in `run_pit_bootstrap.py`), and is the field-standard PIT diagnostic; KL of a
    smoothed histogram can be a secondary score but adds no inferential power.
- **Tier 1 gap-closure — the six partially-done gaps from the reconciliation are now complete**
  (`M3, T1, T3, D1, G2, E4`; see `deep_research/pareto_nbd_extension_gap_analysis.md` §3.0). Every
  item ships code + a result + a smoke test (`tests/test_phase2.py`, 24 pass). Highlights, all
  reinforcing the project thesis (calibration governed by the shared count assumption + correct
  evaluation, invariant to estimator/variant/covariate):
  - **M3 — conformal intervals for the ML forecasters.** `conformal.compare_conformal_ml` +
    `src/run_conformal_ml_study.py` (`results/conformal_ml_study_summary.csv`). A 3-way split
    (train ML / learn warp / test) wraps every forecaster in the same distribution-free
    recalibration as Conformalized BTYD. Recalibration **repairs the parametric PoissonGBM's
    coverage** where its Poisson assumption is too rigid (Dunnhumby PIT-KS 0.241→0.115, cov95
    0.606→0.789, ** paired Wilcoxon; Simulated 0.062→0.049 **); the distribution-free QuantileGBM
    is already calibrated so the warp is ~identity and does no harm (OnlineRetailII 0.037→0.039).
    Closes the interval-comparison asymmetry — ML now competes on honest intervals, not points.
  - **T1 — zero-inflation asymmetry formalized** (`docs/theory_variance_decomposition.md`). The
    MLE closed form is a *mean* (strictly positive); the MCMC point forecast is a *median of draws*
    (admits exact zeros iff >½ the predictive mass is at 0). The asymmetry is median-vs-mean of a
    zero-inflated law, **not** Bayesian-vs-frequentist — MLE-median also zeros, MCMC-mean is
    positive — reconciling Simon's "MCMC assigns exact zeros" footnote with the MCMC ≈ MLE null.
  - **T3 — empirical noise-floor decomposition.** `src/run_noise_floor.py`
    (`results/noise_floor_summary.csv`) + theory-doc section. Scoring the same target at the MLE
    estimate vs the true hyperparameters vs the true individual params shows the **fixable
    (estimation) share of CRPS is ≈0% even at N=500**; error is ~56% counting-noise floor + ~44%
    individual-posterior, none of it hyperparameter estimation. The empirical face of MCMC ≈ MLE,
    and it bounds the achievable gain from any estimation-side extension (E1/E4).
  - **D1 — extended simulation grid.** `run_study.py` parameterised (`--elo/--ehi` for the
    E(λ) range) with new `highfreq` and `largeN` grids. High-frequency (E(λ)≈0.61, 2× Simon's
    ceiling): BTYD stays well-calibrated (MCMC PIT-KS 0.016, cov95 0.98). Large-N scalability
    (`largeN_results.csv`): MCMC ≈ MLE remain calibrated (PIT-KS 0.004–0.014, cov95 ~0.98) **up to
    50,000 customers**, model ≫ heuristic throughout — the null is N-robust and the vectorised
    Gibbs scales.
  - **G2 — time-varying covariate.** `src/covariate_timevarying.py`: a thinned time-varying-rate
    Poisson DGP with a chain-wide promo calendar (2w/8w) + heterogeneous responsiveness, scored via
    the RFM-vs-RFM+promo GBM lens. The promo covariate adds **nothing** (CRPS 0.648 vs 0.650,
    p=0.95) and covariate-blind BTYD is best (0.479): a regular calendar's uplift is absorbed into
    the calibration-estimated baseline rate. **Extends the static-demographics null to the
    time-varying case.** (Scope caveat: a forecast window with *anomalous* promo intensity — the
    parked D2 non-stationarity regime — is where such a covariate would start to matter.)
  - **E4 — Laplace approximate-Bayes tier.** `src/laplace.py`: Gaussian posterior over the log
    hyperparameters from the MLE mode + finite-difference Hessian (eigen-repaired to PD), propagated
    by an augmentation pass identical to the MLE plug-in except θ is redrawn from the Laplace
    Gaussian each step. **Laplace ≈ MLE ≈ MCMC** on all calibration metrics (Simulated CRPS
    0.403/0.404/0.407, PIT-KS ~0.019) — a third analytic route to the estimation-agnostic result,
    alongside amortized inference. (Honest nuance: no wall-clock saving over our already-cheap
    vectorised Gibbs at these N; the middle-tier cost advantage appears only where MCMC is
    genuinely expensive.)
- **Docs — gap-analysis reconciliation:** cross-checked the fresh deep-research gap analysis
  (`deep_research/pareto_nbd_extension_gap_analysis.md`) against the actual codebase and reconciled
  three planning docs. The analysis had been written as if from a cold start against Simon (2025),
  but Phases 1–2 already execute most of it.
  - **`deep_research/pareto_nbd_extension_gap_analysis.md`:** replaced the flat inventory table with a
    **status-aware master table** (✅ done / ◑ partial / ○ open / ⏸ parked, each row carrying the
    module/evidence and what remains); added **§3.0 prioritized remaining sequence** (partials → cheap
    opens → frontier → parked); added **four newly-identified gaps** — `G5` (CLV discounting), `E5`
    (prior sensitivity), `F4` (active-customer definition/horizon sensitivity), `U3` (PIT-KL-vs-KS
    reconciliation) — as §3.9; annotated the original Phase 1/2/3 roadmap with per-item status and a
    banner pointing to §3.0. Score: **30 gaps — 10 done, 6 partial, 14 open (3 parked).** The
    analysis's flagship item (`T2`, timing via Pareto/GGG) is already done.
  - **`ROADMAP.md`:** new "Gap-analysis reconciliation" section with the tiered remaining sequence
    (close partials before opening new work) and a pointer to the master table.
  - **`TIMELINE.md`:** re-ordered the "Still open" roadmap into the same partials-first tiers and
    folded in the four new gaps.
- **Note:** the three raw-notes text files in `deep_research/` (`key_terms.txt`,
  `section_questions.txt`, `goals_and_gaps.txt`) are a separate glossary/explanation workstream and
  were **intentionally left untouched** this session.

### 2026-07-30
- **Docs — Phase 2 overhaul (README + Sphinx site, all tiers):** the docs described only Phase 1;
  brought them current with the whole statistical-vs-ML body of work. **README:** broadened intro,
  a "statistical vs. machine-learned" Key-Features block, refreshed repository-structure tree (all
  Phase 2 modules, six datasets, `results/`, `Makefile`; dropped the now-ignored `paper/`), Phase 2
  runner quickstart + `make reproduce`, and a Documentation-Directory pointing at the selection
  guide. **`docs/api_reference.md`:** added every Phase 2 module (`datasets`, `ml_benchmark`,
  `conformal`, `amortized`, `estimate_bgnbd`, `clv_data`, `clv_benchmark`, `covariate_benchmark`,
  `churn`). **`docs/ARCHITECTURE.md`:** broadened §1 framing, added the statistical-vs-ML section and
  an updated module map. **New topic pages** (`ml_benchmark`, `conformal`, `amortized`, `bgnbd`,
  `clv_benchmark`, `churn`) plus a `selection.md` decision guide, wired into a restructured
  `index.rst`. **`TIMELINE.md`:** added the M7 milestone and corrected the roadmap (several "planned"
  items are done). Sphinx build succeeds (only the two pre-existing `_static`/`mermaid` warnings; no
  broken refs from the new pages).
- **Added — Phase 2 manuscript (expanded full draft):** `paper/manuscript_phase2.tex`, a
  self-contained Springer `sn-jnl` paper titled *"Non-contractual churn: statistical or
  machine-learned? A calibration benchmark of purchase, value, and timing forecasts"* (**25 pp**,
  compiles clean via `latexmk`; 24 references resolved, zero undefined). One combined paper folding
  in all Phase 2 dimensions — counts, monetary CLV, churn, and timing — around the unifying thesis
  that the shared parametric count assumption governs calibration, invariant to estimator
  (MLE≈MCMC≈amortized) and variant (Pareto/NBD≈BG/NBD), and is repairable model-agnostically
  (Conformalized BTYD) or structurally (Pareto/GGG timing). Expanded from the initial 18 pp draft
  with a formal problem-setup/notation section, full model likelihoods and predictive construction,
  formal CRPS/PIT/coverage/ECE definitions, per-dataset descriptions, three algorithm boxes (Gibbs,
  conformal recalibration, amortized net), a managerial decision-rule table, and extended-results
  appendices (accuracy/sharpness, 95% coverage, forecast-time `x>0` conditioning).
- **Added — reproducible paper assets:** `src/make_phase2_figures.py` (six figures →
  `paper/figures/fig_p2_*.png`) and `src/make_phase2_tables.py` (ten LaTeX tables emitted from
  `results/*_summary.csv`, matching the Phase 1 traceable-tables convention); `paper/refs_phase2.bib`
  for the ML/conformal/ECE references (Kuleshov 2018, Wang 2019, Friedman 2001, Koenker 1978, Guo
  2017, Lilliefors 1967, etc.), passed alongside `refs.bib`.
- **Added — planning:** `paper/phase2_outline.md`, the section-by-section scaffold (thesis, arc,
  results→asset map) the manuscript was drafted from.
- **Changed — `.gitignore`:** the `paper/` directory is now ignored — the research manuscript is a
  separate deliverable, kept out of the code repo. Already-tracked Phase 1 paper files are
  undisturbed; the new Phase 2 paper and future paper files are excluded going forward. The
  `src/make_phase2_*` reproducibility scripts stay tracked (they are code, not the paper).
- **Added — alternative typesettings (style experiment):** `src/make_phase2_variants.py` extracts the
  shared body of `manuscript_phase2.tex` into `paper/phase2_body_std.tex` and wraps it in two
  standard-`article` styles — `manuscript_phase2_modern.tex` (Times + New TX math, blue sans section
  headings, coloured links; 21 pp) and `manuscript_phase2_elegant.tex` (Palatino/newpx, centred
  small-caps headings, classic rules; 23 pp). Both compile clean (0 undefined citations) via natbib +
  `plainnat`. The Springer `sn-jnl` original is left untouched as the baseline.

### 2026-07-29
- **Planning:** added the **Phase 2** expansion plan to `ROADMAP.md` — a calibration benchmark
  of *statistical vs. machine-learning* customer forecasting (12 sequenced items: ML comparators,
  new public/Kaggle datasets, conformal recalibration, amortized neural inference, covariates,
  churn scoring, more BTYD variants, engineering maturity).
- **Added — Phase 2 Step 1:** `src/ml_benchmark.py` — a Poisson gradient-boosted RFM forecaster
  (`HistGradientBoostingRegressor(loss="poisson")`) whose Poisson predictive is scored under the
  existing CRPS / randomized-PIT / coverage engine, with a fair train/test customer split against
  Pareto/NBD (`compare_btyd_vs_gbm`).
- **Added — Phase 2 Step 3 (dataset loaders):** `src/datasets.py` — ingestion for four public
  benchmarks (Online Retail II, Olist, Dunnhumby, Ta-Feng) → the standard cohort summary via
  `elog_to_summary`; smoke-tested. Active rates span 1.6% (Olist, extreme zero-inflation) → 96%
  (Dunnhumby, extreme density), far wider than CDNow/Grocery alone.
- **Added — Phase 2 Step 4 (cross-dataset benchmark):** `src/run_ml_benchmark.py` +
  `results/ml_benchmark.csv`/`.log`. First pass (single seed, all customers): BTYD sharper on the
  classic sparse sets (CDNow, Grocery); on **Online Retail II, BTYD miscalibrates badly (PIT-KS
  0.20) and the GBM wins on both accuracy and calibration**; on extreme zero-inflation (Olist) the
  two are indistinguishable; on extreme density (Dunnhumby) BTYD wins but *both* are poorly
  calibrated. No universal winner — the calibration lens localizes where BTYD's assumptions break.
  Needs multi-seed confirmation before it becomes a paper claim.
- **Confirmed — Phase 2 Step 4 (multi-seed: 15 seeds × 7 datasets, paired Wilcoxon):**
  `src/run_ml_study.py` + `results/ml_study_summary.csv`. The map holds with tight sd and
  significance. Control passes (BTYD wins both axes on Simulated). BTYD wins-or-ties on 5/7 real
  datasets; **on Online Retail II BTYD's calibration collapses (PIT-KS 0.211±0.01 vs GBM 0.054)
  and it is also less accurate — ML wins both**, a confirmed counterexample to "structure always
  wins." On dense Dunnhumby *neither* model is well-calibrated (0.17–0.23). Multi-seed corrected
  a single-seed over-read (CDNow calibration is a tie, not a GBM win).
- **Added — Phase 2 Step 2 (stronger ML comparators):** `ml_benchmark.py` gains
  `hurdle_gbm_forecast` (zero-inflated hurdle — a P(active) classifier × shifted-Poisson positive
  count; the count analog of ZILN) and `quantile_gbm_forecast` (distribution-free multi-quantile
  GBM), plus `compare_all` scoring BTYD against all three ML models. Smoke test on the datasets
  where the Poisson assumption fails: the **distribution-free QuantileGBM is best on both accuracy
  and calibration** — Online Retail II PIT-KS **0.040** (vs BTYD 0.231, Poisson-GBM 0.072) and
  dense Dunnhumby **0.070** (vs BTYD 0.154, Poisson-GBM 0.253). Localizes BTYD's miscalibration to
  the parametric count assumption. **Confirmed by the full four-method multi-seed study (15 seeds ×
  7 datasets; all headline differences p≤6.1e-5 — every seed agrees):** BTYD wins accuracy AND
  calibration on Simulated/Grocery and stays sharpest on sparse CDNow; the distribution-free
  QuantileGBM wins both axes on Online Retail II, Dunnhumby and Ta-Feng (Dunnhumby PIT-KS 0.058 vs
  BTYD 0.169); the HurdleGBM is best-calibrated on the zero-heavy sets (CDNow/Online Retail/Olist).
  Conclusion: BTYD's miscalibration is the parametric-Poisson count assumption; distribution-free
  ML repairs it in the regimes where that assumption breaks.
- **Added — Phase 2 Step 5 (Conformalized BTYD):** `src/conformal.py` — distributional
  recalibration (Kuleshov, Fenner & Ermon 2018) of the BTYD predictive via an isotonic
  quantile-warp learned on a held-out calibration split (`recalibrate_samples`,
  `compare_conformal`). Smoke test: repairs BTYD's worst failure — Online Retail II PIT-KS
  **0.196→0.026** (CRPS 0.776→0.660, now beating the best ML), Dunnhumby 0.177→0.105 — while
  leaving already-calibrated Grocery untouched (0.037→0.042). Keeps BTYD's cheap fit +
  interpretability while fixing coverage. **Confirmed by the multi-seed before/after study (15
  seeds × 7 datasets, paired Wilcoxon):** significantly repairs every miscalibrated set — Online
  Retail II PIT-KS 0.212→0.044, Dunnhumby 0.164→0.097, Ta-Feng 0.072→0.027, CDNow 0.056→0.034
  (all p<0.001) — with accuracy preserved or improved (Online Retail CRPS 0.78→0.65), and no
  meaningful harm where already calibrated (Grocery unchanged). Recalibrated BTYD on Online Retail
  now matches the best ML on calibration and beats it on accuracy.
- **Added — Phase 2 Step 6 (amortized neural inference):** `src/amortized.py` +
  `run_amortized_check.py`. An MLP maps cohort summary statistics → Pareto/NBD parameters (trained
  once on 4000 simulated cohorts), so inference for any new cohort is a single forward pass — no
  sampler, no per-cohort optimisation. Confirmed: on 25 held-out simulated cohorts amortized ≈ MCMC
  (CRPS p=0.51; PIT-KS 0.032 vs 0.037, amortized marginally better), and it matches-or-beats MCMC
  calibration on every real dataset (Online Retail 0.121 vs 0.207). A third, *instant* estimation
  route confirming forecast calibration is estimation-method-agnostic.
- **Added — Phase 2 Step 7 (probabilistic CLV, first pass):** `src/clv_data.py` (monetary loaders
  + CLV summary for Online Retail II / Ta-Feng / Dunnhumby) and `src/clv_benchmark.py` comparing
  Pareto/NBD + Gamma-Gamma vs. a deep zero-inflated-lognormal MLP (ZILN, Wang et al. 2019, torch)
  on the monetary CLV target under CRPS/PIT/coverage. Smoke test shows a calibration-vs-sharpness
  tradeoff: BTYD+GG far more accurate but miscalibrated on Online Retail (CRPS 418, PIT-KS 0.215);
  ZILN well-calibrated (0.027) but imprecise (heavy lognormal tail); on dense Dunnhumby ZILN wins
  both (PIT-KS 0.048 vs 0.127, equal CRPS). ZILN then tuned (validation early-stop + heavy-tail cap
  fixed the over-dispersion: Online Retail CRPS 1744→519). **Confirmed by the multi-seed study (15
  seeds × 3 monetary datasets, paired Wilcoxon, `run_clv_study.py`):** the deep ZILN is
  significantly better calibrated than BTYD+Gamma-Gamma on every dataset (Online Retail PIT-KS
  0.212→0.031, Ta-Feng 0.082→0.020, Dunnhumby 0.143→0.073; all p<0.001) at comparable accuracy
  (CRPS tied on Ta-Feng/Dunnhumby, BTYD+GG a bit sharper on Online Retail). Extends the count
  finding to money: structural CLV inherits the Poisson miscalibration; the distribution-learning
  ZILN stays calibrated.
- **Added — Phase 2 Step 7 (covariate value):** `src/covariate_benchmark.py`. On the 801
  demographics-carrying Dunnhumby households, adding demographics (age/income/marital/home/kids) to
  the ML count model does NOT improve calibration (PIT-KS 0.206→0.205, paired Wilcoxon p=0.77) or
  sharpness — RFM already captures what matters; the dense-data miscalibration is about the count
  distribution, not missing covariates.
- **Building — Phase 2 Steps 8–12:** (a) **Step 8 timing** — added `t_next`/`litt` to the data
  pipeline and `run_timing_study.py`; smoke test shows Pareto/GGG beats Pareto/NBD on next-purchase
  timing for regular data (MdAE 2.68 vs 4.37 at k=3), addressing Simon's stated timing failure.
  (b) **Step 9 churn** — `churn.py` + `run_churn_study.py` score P(active) calibration (Brier +
  ECE) for BTYD vs an ML classifier. (c) **Step 10 BG/NBD** — `estimate_bgnbd.py` (MLE + vectorised
  `min(Geometric(p), Poisson(λT*))` predictive; recovers E(λ), competitive calibration) +
  `run_bgnbd_study.py`. (d) **Step 11 rigor** — `run_pit_bootstrap.py`, a parametric-bootstrap
  parameter-adjusted PIT-KS null. (e) **Step 12 tests** — `tests/test_phase2.py` (6 numerical
  tests for the new modules, all passing). **All confirmed by multi-seed studies:** Step 8 timing —
  Pareto/GGG beats Pareto/NBD on next-purchase median error where regular (Sim k=3 3.23 vs 4.49,
  Grocery 2.98 vs 3.89, p<0.001). Step 9 churn — BTYD's P(active) well-calibrated where its
  assumptions hold, badly miscalibrated on misspecified/dense data (Online Retail ECE 0.185 vs ML
  0.051), matching the count/CLV story. Step 10 — Pareto/NBD and BG/NBD essentially interchangeable
  (CRPS within 0.5%, calibration close, both broken on misspecified data): model variant is
  immaterial within the family. Step 11 — the naive 1.36/√n PIT-KS critical value is ~10% too small
  (Lilliefors); CDNow's mild departure survives the parameter-adjusted bootstrap null, Grocery is
  calibrated.
- **Docs:** added `docs/datasets.md` — why data age is irrelevant to a calibration study and why we
  avoid newer synthetic / cross-sectional datasets; wired into the Sphinx toctree.
- **Engineering (Phase 2 Step 12, partial):** added GitHub Actions CI
  (`.github/workflows/ci.yml` — pytest on py3.9/3.11/3.12 + flake8), `CITATION.cff`, and a
  `Makefile` (`make reproduce` / test / lint / format / docs / paper); `pyproject.toml` now
  declares `black`/`flake8` in `[dev]` and a `[ml]` extra (`scikit-learn`).
- **Process:** started keeping this dated development log in the changelog.

### 2026-07-28
- **Fixed — CLV posterior (`clv.py`):** `sample_posterior_nu` now samples the mean transaction
  value from the correct **Inverse-Gamma** posterior instead of a Gamma. The previous code
  returned per-customer mean spend ~1/observed (orders of magnitude too small and anti-correlated
  with the data); posterior spend now tracks observed spend with proper shrinkage.
- **Fixed — `timing.py`:** the empty-input branch of `score_timing_forecast` now returns the
  `timing_MAE` key (was `timing_nAE`), so cross-cohort aggregation no longer breaks.
- **Added:** numerical regression tests `test_clv_posterior_spend_is_realistic` (posterior spend
  tracks observed, correlation > 0.9) and `test_parameter_recovery` (MLE/MCMC recover `E(λ)` and
  agree); documentation suite `docs/ARCHITECTURE.md`, `docs/DEVELOPMENT.md`, `CONTRIBUTING.md`,
  `TIMELINE.md`, `CHANGELOG.md`, `SECURITY.md`, and a Documentation Directory in the README.
- **Changed:** removed the unused `seaborn` dependency from `pyproject.toml`; clarified the README
  (Pyodide app is "no-server-required", CDN-loaded, not "standalone"; softened "proves" to "shows …
  via a law-of-total-variance scaling argument").

## [1.0.0] — 2026-07-28

First public release.

### Added
- **Estimation:** robust bounded multi-start MLE and a pure-`numpy` Abe (2009)/BTYDplus
  data-augmentation MCMC Gibbs sampler (`estimate.py`); common-`k` Pareto/GGG augmented
  sampler (`estimate_ggg.py`).
- **Scoring:** sample CRPS, Laplace-floored discrete log score, Czado et al. (2009)
  randomized PIT, interval coverage, and sharpness (`score.py`, `logscore_check.py`).
- **Study:** simulation runners and analysis producing the paired Wilcoxon /
  Benjamini–Hochberg and TOST equivalence results, tables, and figures.
- **Extensions:** purchase-timing forecasting `t_{x+1}` (`timing.py`, Extension B) and
  Gamma-Gamma probabilistic CLV (`clv.py`, Extension E).
- **Empirical validation** on the CDNow and Grocery public benchmarks (`empirical.py`).
- **Convergence diagnostics:** split-R-hat, ESS, and forecast-score reproducibility
  across overdispersed chains (`convergence.py`).
- **Paper:** Springer Nature `sn-jnl` manuscript, *"Non-contractual churn with MCMC: are
  Pareto/NBD purchase forecasts calibrated?"*
- **Tooling:** PEP 621 packaging, MIT license, pytest suite, Sphinx/ReadTheDocs docs, and
  a Pyodide interactive web application.

[Unreleased]: https://github.com/pranava-baascaran/pareto-nbd-extension/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/pranava-baascaran/pareto-nbd-extension/releases/tag/v1.0.0
