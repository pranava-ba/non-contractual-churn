# Worker Lanes (fast jobs never wait behind MCMC) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Stop a slow high-precision (MCMC) job, which can run for up to `PARETO_MCMC_TIMEOUT_S = 600` s, from blocking every quick job queued behind it.

**Architecture:** Two Redis queues ("lanes"): the existing `kJobQueueKey` becomes the *fast* lane and a new `kSlowJobQueueKey` carries every job whose fit will be MCMC. The API routes a job at enqueue time using the same `ChooseFitMethod(mode, n_customers)` the worker uses (it already ingests the CSV at upload for validation, so `n` is known; refits are always slow). The `worker` binary runs one loop per lane in its own thread: `PARETO_FAST_WORKERS` (default 2) threads on the fast queue and `PARETO_SLOW_WORKERS` (default 1) on the slow queue, each with its own Redis client; the Drogon DB client is shared (thread-safe).

**Tech Stack:** C++17 (Drogon, Catch2), Redis, Postgres.

**Spec:** `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md` (§4.2 API / worker description; Phase 6 caveats listed in `CHANGELOG.md`)

## Global Constraints

- Worker contract (`worker.hpp`): `ProcessOneJob` never throws; a loop iteration's unexpected exception costs at most that one job, never the thread or process.
- Test isolation: tests must never use the production queue keys (a live `worker` would steal test jobs). Tests use `kTestJobQueueKey` and the new `kTestSlowJobQueueKey`; tests that enqueue must dequeue what they push.
- Windows build: C++ builds go through `vcvars64.bat` (`C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat`); tree is `cpp/build` (Ninja). `--target unit_tests` does NOT relink `api_server`/`worker` — build those too. Kill api_server/worker before relinking. Docker Desktop is running with Postgres/Redis up; DB/Redis tests must actually RUN, not skip. Windows `min`/`max` macros: wrap `std::min`/`std::max` in parentheses if needed.
- Existing fast-path behaviour is unchanged: with no MCMC jobs, everything flows through the fast queue exactly as before.

## Review Focus

1. A fast job enqueued while a slow job is running completes without waiting (Task 2 test).
2. Routing agrees with the worker's own `ChooseFitMethod` decision; a mis-routed job still completes correctly (the worker still decides the method itself), only latency differs (Task 1).
3. Refit jobs always go to the slow lane; an invalid/failed enqueue still marks the job failed with the 503 (Task 1).
4. Threads: each lane has its own Redis client; a stop flag lets loops exit between `BLPOP` timeouts; no shared mutable state besides the DB client (Task 2).

---

### Task 1: Slow-lane queue key and API routing

**Files:**
- Modify: `cpp/include/pareto_nbd/queue.hpp` (add `kSlowJobQueueKey`, `kTestSlowJobQueueKey`)
- Modify: `cpp/include/pareto_nbd/fit_policy.hpp`, `cpp/src/fit_policy.cpp` (add `IsSlowLane`)
- Modify: `cpp/include/pareto_nbd/api_routes.hpp`, `cpp/src/api_routes.cpp` (route by lane; new `slow_queue_key` parameter)
- Modify: `cpp/src/api_main.cpp` only if it needs to pass the key (default is the production key)
- Modify: `cpp/tests/test_server_fixture.cpp/.hpp` (pass `kTestSlowJobQueueKey`)
- Test: `cpp/tests/test_fit_policy.cpp`, `cpp/tests/test_uploads_endpoint.cpp`, `cpp/tests/test_refit_endpoint.cpp`

**Interfaces:**
- Produces: `inline const std::string kSlowJobQueueKey = "pareto_nbd:jobs:slow_queue";`, `inline const std::string kTestSlowJobQueueKey = "pareto_nbd:jobs:test_slow_queue";`, `bool IsSlowLane(FitMode mode, size_t n_customers);` (true exactly when `ChooseFitMethod(mode, n_customers).method == FitMethod::Mcmc`), and `RegisterApiRoutes(..., const std::string& queue_key = kJobQueueKey, const std::string& slow_queue_key = kSlowJobQueueKey)` (read `api_routes.hpp` for the exact current signature and keep argument order, appending the new parameter last).

- [ ] **Step 1: Write the failing tests.** In `test_fit_policy.cpp`: `IsSlowLane(FitMode::Fast, 100)` is false; `IsSlowLane(FitMode::Auto, 10)` false (below `kAutoMcmcMinCustomers`); `IsSlowLane(FitMode::Auto, 100)` true; `IsSlowLane(FitMode::Auto, kAutoMcmcMaxCustomers + 1)` false; `IsSlowLane(FitMode::Mcmc, 100)` true; `IsSlowLane(FitMode::Mcmc, kMcmcMaxCustomers + 1)` false. In `test_uploads_endpoint.cpp`, mirroring the existing queue-checking tests there: a tiny CSV with `?fit_mode=fast` lands on the **test fast queue** and nothing lands on the test slow queue; a CSV with at least `kAutoMcmcMinCustomers` (50) distinct customers and `?fit_mode=mcmc` lands on the **test slow queue** and not the fast one. Each test dequeues what it pushed (`DequeueJob(redis, 1, key)`). In `test_refit_endpoint.cpp`: a successful refit's job id is found on the test slow queue (dequeue it).
- [ ] **Step 2: Run to verify failure.** Build `unit_tests`; expected compile errors (`IsSlowLane`, `kTestSlowJobQueueKey` undeclared).
- [ ] **Step 3: Implement.** Add the two keys to `queue.hpp` with comments in the file's style (the slow key is the production lane for MCMC jobs; the test key is isolated for the same reason as `kTestJobQueueKey`). `IsSlowLane` in `fit_policy.cpp`: `return ChooseFitMethod(mode, n).method == FitMethod::Mcmc;`. In the upload handler, capture the `ingest_csv` result already called for validation (`auto features = pareto_nbd::ingest_csv(...)` inside the existing try) and enqueue on `IsSlowLane(*mode, features.x.size()) ? slow_queue_key : queue_key`; refit enqueues on `slow_queue_key`. Thread the new `slow_queue_key` parameter through `RegisterApiRoutes` and capture it in the two handlers. `test_server_fixture` passes `kTestSlowJobQueueKey`.
- [ ] **Step 4: Run to verify pass.** Build `unit_tests api_server worker`; run `cpp\build\unit_tests.exe "[api]"` then the full `unit_tests.exe`. Expected: all pass; flush any stale keys `pareto_nbd:jobs:test_queue` and `pareto_nbd:jobs:test_slow_queue` in Redis if an earlier failed run left ids behind (`docker compose exec redis redis-cli DEL ...`).
- [ ] **Step 5: Commit** `feat(api): route MCMC jobs to a separate slow-lane queue`.

---

### Task 2: Lane loops in the worker binary

**Files:**
- Modify: `cpp/include/pareto_nbd/worker.hpp`, `cpp/src/worker.cpp` (add `RunWorkerLoop`)
- Modify: `cpp/src/worker_main.cpp` (spawn lane threads)
- Test: `cpp/tests/test_worker.cpp`

**Interfaces:**
- Consumes: `kJobQueueKey`, `kSlowJobQueueKey`, `DequeueJob`, `ProcessOneJob`, `ConnectRedis` (Task 1 / existing).
- Produces: `void RunWorkerLoop(drogon::nosql::RedisClientPtr redis, drogon::orm::DbClientPtr db, UploadStorage& storage, const std::string& queue_key, const std::atomic<bool>& stop, int poll_timeout_seconds = 5);` — loops `DequeueJob(redis, poll_timeout_seconds, queue_key)` + `ProcessOneJob` until `stop` is true; each iteration is wrapped in try/catch (std::exception and `...`) so one bad iteration never ends the loop.

- [ ] **Step 1: Write the failing tests** in `test_worker.cpp` (use `SKIP` guards like neighbouring tests; `kSmallCsv`, `LocalDiskStorage("./data/test_worker_uploads")` and the insert helpers exist there):
  1. *RunWorkerLoop processes a queued job and exits on stop:* insert a queued job (fit_mode `fast`), `EnqueueJob` its id on `kTestJobQueueKey`, start `RunWorkerLoop(redis, db, storage, kTestJobQueueKey, stop, 1)` in a `std::thread`, poll the DB (max ~20 s, 100 ms steps) until `status='done'`, set `stop=true`, join; assert done.
  2. *A slow-lane job does not block the fast lane:* two loops on two different test queues (`kTestJobQueueKey`, `kTestSlowJobQueueKey`), two Redis clients. Put the slow-lane loop in a state where it is busy: set `PARETO_MCMC_CLI` to a fake CLI that sleeps (there is `cpp/tests/fixtures/fake_mcmc_cli.py`; add `cpp/tests/fixtures/sleepy_mcmc_cli.py` that sleeps 6 s then behaves like the fake one — copy its output format exactly), enqueue an `mcmc`-mode job on the slow test queue (the CSV must have ≥ `kAutoMcmcMinCustomers`... no — `fit_mode=mcmc` runs MCMC for any cohort up to `kMcmcMaxCustomers`), then enqueue a fast job on the fast test queue; assert the fast job reaches `done` while the MCMC job's status is still `running`. Clean up: wait for the MCMC job to finish before the test ends, dequeue leftovers, reset `PARETO_MCMC_CLI`.
  3. *A throwing iteration does not end the loop:* enqueue the string `not-a-uuid` followed by a real job on the test queue; assert the real job still reaches `done` (the malformed id is handled inside `ProcessOneJob`, which already marks failed best-effort; this test pins the loop's resilience).
- [ ] **Step 2: Run to verify failure.** Build `unit_tests`; expected compile error (`RunWorkerLoop` undeclared).
- [ ] **Step 3: Implement.** `RunWorkerLoop` in `worker.cpp`:

```cpp
void RunWorkerLoop(drogon::nosql::RedisClientPtr redis, drogon::orm::DbClientPtr db,
                   UploadStorage& storage, const std::string& queue_key,
                   const std::atomic<bool>& stop, int poll_timeout_seconds) {
    while (!stop.load()) {
        // Last line of defence (moved from worker_main): ProcessOneJob is documented never to
        // throw, but an unexpected exception from any iteration (dequeue included) must cost
        // at most that one job, never the thread.
        try {
            auto job_id = DequeueJob(redis, poll_timeout_seconds, queue_key);
            if (!job_id) { continue; }
            std::cout << "worker[" << queue_key << "]: processing job " << *job_id << "\n";
            ProcessOneJob(*job_id, db, storage);
        } catch (const std::exception& e) {
            std::cerr << "worker: unexpected error in job loop (continuing): " << e.what() << "\n";
        } catch (...) {
            std::cerr << "worker: unexpected non-standard error in job loop (continuing)\n";
        }
    }
}
```

Declare it in `worker.hpp` (add `#include <atomic>` and `#include "pareto_nbd/queue.hpp"` / the Drogon redis header as needed) with a doc comment. Rewrite `worker_main.cpp`: read `PARETO_FAST_WORKERS` (default 2) and `PARETO_SLOW_WORKERS` (default 1) from the environment (clamp to ≥ 0 and ≤ 16, `slow = 0` disables the slow lane, but then at least one fast worker must exist), connect Postgres once with a pool of size `fast + slow + 1` (`ConnectDb(kTestConnString, pool)`), and per thread connect its own Redis client (`ConnectRedis`); exit 1 with the existing message if Postgres or any Redis is unreachable; `LocalDiskStorage storage("./data/uploads")` shared (it is stateless apart from the root path — confirm by reading `storage.cpp` and report if it is not thread-safe); one `std::atomic<bool> stop{false}`; spawn threads, then join (the process runs until killed, as today). Print `worker: N fast + M slow lane thread(s), polling for jobs...`.
- [ ] **Step 4: Run to verify pass.** Build `unit_tests api_server worker`; run `cpp\build\unit_tests.exe "[worker]"` then the full suite. Also a live check: start `worker` (kill it afterwards) from the same cwd as the API, upload one `fit_mode=mcmc` CSV (with `PARETO_MCMC_TIMEOUT_S` default) via `curl`/the smoke script and, while it runs, upload a tiny `fit_mode=fast` CSV; record that the fast job finishes first with timestamps. Then run `node frontend/scripts/smoke.mjs` (needs the frontend dev server on :5173 and api_server running; kill all afterwards). Expected: all pass.
- [ ] **Step 5: Commit** `feat(worker): run fast and slow lanes on separate threads`. Also update `CHANGELOG.md` (dated entry: the lane design, env vars `PARETO_FAST_WORKERS`/`PARETO_SLOW_WORKERS`, the measured fast-job-during-MCMC latency) and strike the "worker is single-threaded" caveat in the Phase 6 notes (grep `single-threaded` in `CHANGELOG.md` and `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md` and update wording where it appears).

---

## Self-Review

- **Spec coverage:** the only open item is the Phase 6 caveat "worker is single-threaded so an MCMC job blocks later jobs"; Task 1 (routing) plus Task 2 (lanes) remove it. The other two Phase 6 caveats (`mcmc/` file cleanup, refit not checking the upload still exists) are out of scope here.
- **Placeholders:** none; the two spots that say "read the file" (`RegisterApiRoutes` signature, `storage.cpp` thread-safety) name exactly what to confirm.
- **Type consistency:** `kSlowJobQueueKey`, `kTestSlowJobQueueKey`, `IsSlowLane`, `RunWorkerLoop` and the appended `slow_queue_key` parameter are named identically in both tasks.
- **Known limitation:** routing is decided at upload; if the worker's own `ChooseFitMethod` disagrees (it should not, same inputs) the job is still processed correctly, only on the other lane.
