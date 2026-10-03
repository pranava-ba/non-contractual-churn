# MCMC File Hygiene and Refit Upload Check Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Close two deferred Phase 6 caveats: `mcmc/` intermediates are never cleaned up, and `POST /jobs/{id}/refit` does not check that the original upload still exists.

**Architecture:** Add `Remove(key)` to `UploadStorage`. `RunMcmcFit` deletes its two throwaway intermediates (`mcmc/<job>_cohort.csv`, `mcmc/<job>_fit.json`) on every exit path, and also deletes a partial `mcmc/<job>_draws.npz` when the run fails (the draws file is kept on success: `jobs.mcmc_draws_path` points at it for future use). The refit endpoint returns 409 `{"error": "the original upload is no longer available"}` when `storage->Exists(upload_path)` is false, before inserting a job.

**Tech Stack:** C++17 (Drogon, Catch2), Postgres, Redis.

**Spec:** `docs/superpowers/specs/2026-09-26-clv-forecasting-saas-design.md` (Phase 6 caveats are listed in `CHANGELOG.md`)

## Global Constraints

- Worker contract: MCMC must never fail a job; cleanup failures are swallowed (best-effort), never thrown out of `RunMcmcFit`.
- Test isolation: tests use `kTestJobQueueKey` / `kTestSlowJobQueueKey` and must dequeue what they push (refit jobs go to the slow test queue).
- Windows build via `vcvars64.bat` (`C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat`), tree `cpp/build` (Ninja); build `unit_tests api_server worker`; kill api_server/worker before relinking. Docker Postgres/Redis are running; DB tests must RUN, not skip. Wrap `std::min/max` in parentheses if Windows macros bite.
- The draws file is intentionally retained on success. Do not delete it, and do not add a retention/expiry policy in this plan.

## Review Focus

1. Intermediates are gone after success, timeout, non-zero exit, bad JSON and "no output" paths; the draws file survives only on success.
2. `Remove` of a missing key is a no-op; a `..` or absolute key cannot escape the storage root (match how `GetPath` guards keys today).
3. Refit of a job whose upload file was deleted returns 409 and inserts no job and enqueues nothing.

---

### Task 1: Storage Remove, MCMC cleanup, refit upload check

**Files:**
- Modify: `cpp/include/pareto_nbd/storage.hpp`, `cpp/src/storage.cpp` (add `virtual void Remove(const std::string& key) = 0;` and the `LocalDiskStorage` override; best-effort, no throw if missing)
- Modify: `cpp/src/mcmc_fit.cpp` (cleanup on every exit path)
- Modify: `cpp/src/api_routes.cpp` (refit upload-exists check; capture `storage` in the refit handler)
- Modify: any test double implementing `UploadStorage` (grep `: public UploadStorage` / `UploadStorage` in `cpp/tests/` and update)
- Test: `cpp/tests/test_storage.cpp`, `cpp/tests/test_mcmc_fit.cpp`, `cpp/tests/test_refit_endpoint.cpp`

**Interfaces:**
- Produces: `UploadStorage::Remove(const std::string& key)` (pure virtual; `LocalDiskStorage` removes the file, ignoring a missing file and errors).

- [ ] **Step 1: Write the failing tests.** `test_storage.cpp`: `Put` then `Remove` makes `Exists` false; `Remove` of a never-written key does not throw. `test_mcmc_fit.cpp` (read the existing tests there and reuse their fake-CLI/env helpers): after a successful `RunMcmcFit` the `mcmc/<job>_cohort.csv` and `mcmc/<job>_fit.json` keys do not exist but the draws key does (when the fake CLI writes one; if it does not, extend `cpp/tests/fixtures/fake_mcmc_cli.py` minimally to write a small draws file when `--draws` is given, keeping its existing contract); after each failure path the existing tests cover (timeout, non-zero exit, bad JSON, missing output), none of the three keys exist. `test_refit_endpoint.cpp`: create a done job whose `upload_path` key was never stored (or stored then removed), `POST /jobs/{id}/refit` -> 409 with `{"error":"the original upload is no longer available"}`, no row with that `source_job_id`, and the slow test queue is empty.
- [ ] **Step 2: Run to verify failure.** Build `unit_tests`; expected compile error (`Remove` not a member) then failing assertions.
- [ ] **Step 3: Implement.** `LocalDiskStorage::Remove`: resolve the path with the same key handling `GetPath`/`Put` use (read `storage.cpp` first and reuse its guard), `std::error_code ec; std::filesystem::remove(path, ec);`. In `RunMcmcFit`, add a small local RAII/`auto cleanup = [&]{...}` that calls `storage.Remove` on `cohort_key` and `fit_key` (each in its own try/catch(...) so cleanup never throws), invoke it on every return path (success and each `Unavailable(...)` return — an RAII guard struct declared right after the keys are computed is the least error-prone), and on every failure path also remove `draws_key`; on success keep `draws_key`. The JSON parse must read `fit_key` before cleanup runs (RAII guarantees that since it fires at scope exit). Refit handler: capture `storage`; after the `status`/`fit_method` checks and before the pending-refit check, `if (!storage->Exists(rows[0]["upload_path"].as<std::string>())) { callback(JsonResponse({{"error", "the original upload is no longer available"}}, drogon::k409Conflict)); return; }`.
- [ ] **Step 4: Run to verify pass.** Build `unit_tests api_server worker`; run `cpp\build\unit_tests.exe "[storage],[mcmc],[refit]"` (use the test tags that exist in those files) and the full `unit_tests.exe`. Expected: all pass, DB tests ran. Add a CHANGELOG entry (dated worklog style): the two caveats closed, draws retained on purpose.
- [ ] **Step 5: Commit** `fix(worker): clean up MCMC intermediates; refit checks the upload still exists`.

---

## Self-Review

- **Spec coverage:** covers the two remaining Phase 6 caveats (file cleanup, refit upload check); the draws-retention policy is explicitly out of scope.
- **Placeholders:** none; the one "read storage.cpp first" names exactly what to reuse.
- **Type consistency:** `UploadStorage::Remove(const std::string&)` used identically in storage, mcmc_fit and tests.
