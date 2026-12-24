# UI Redesign Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Turn the two-screen app into a dark-themed workspace: past forecasts in a sidebar, four tabs per forecast, and "What to do" first.

**Architecture:** Two small API additions (forecast names with a list endpoint, and a "slipping away" segment), then SvelteKit changes on top of the existing components. No model or number changes.

**Tech Stack:** C++20 / Drogon / Postgres, SvelteKit (Svelte 5 runes), ECharts, Catch2, Vitest.

**Spec:** `docs/superpowers/specs/2026-12-24-ui-redesign-design.md`

## Global Constraints

- Hand-written CSS with tokens. No component library, no web fonts, nothing fetched from the internet at run time.
- Tokens: `--bg #14161a`, `--card #1c1f25`, `--side #0e1013`, `--fg #eceef2`, `--muted #8d95a3`, `--line #2a2e36`, `--accent #e8b34b`, `--on-accent #1a1405`, `--warn #e8a15a`, `--bad #f08a8a`, `--good #7ecf9a`, radius `4px`, headings `ui-monospace, Consolas, monospace`.
- Body text contrast at least 4.5:1, visible keyboard focus, keyboard-operable tabs, sidebar collapses below 800 px.
- Wording: "P(alive)" reads "Still active" (technical term in a `title` tooltip); "CLV" reads "Value", expanded once per screen. No text claims an offer changes anyone's behaviour. No Retention placeholder.
- The frontend tolerates an API that omits the new fields.
- New build output goes on D: (`D:\pareto\build`, `D:\pareto\dist`). Reuse the installed libraries at `C:\vcpkg-installed\overlay-test`; set `VCPKG_DEFAULT_BINARY_CACHE=D:\pareto\vcpkg-cache`.
- Commit locally after each task. No Claude co-author or attribution lines (project rule). Do not push.

**C++ build and test** (from PowerShell, through a `.bat` that first calls `vcvars64.bat`; Docker Desktop running and `docker compose up -d`):

```bat
cmake -S cpp -B D:\pareto\build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows -DVCPKG_OVERLAY_TRIPLETS=%CD%/cpp/triplets -DVCPKG_INSTALLED_DIR=C:/vcpkg-installed/overlay-test
cmake --build D:\pareto\build
D:\pareto\build\unit_tests.exe
```

**Frontend test:** `cd frontend; npm test` and `npm run check`.

Before Task 1, run both suites once and record the baseline (last recorded: 298 C++ cases, 143 frontend tests).

## Review Focus

- A file name with accents, emoji, over 120 bytes, only spaces or invalid UTF-8: the upload succeeds and every list still loads (Task 1).
- Jobs made before this change (no name): listed as "Forecast <date>" (Task 1).
- No amount column, or no `ok` rows: no slipping card and no "$0" figures (Tasks 2, 5).
- A forecast deleted while listed or open: it leaves the sidebar and its page says not found (Task 3).
- An unknown `?tab=` value, or reload on a tab: falls back to "What to do", or stays on the tab (Task 5).

---

### Task 1: Forecast names and the list endpoint

**Files:** Modify `db/schema.sql`, `cpp/include/pareto_nbd/db.hpp`, `cpp/src/api_routes.cpp`, `cpp/tests/test_db.cpp`, `cpp/tests/test_jobs_endpoint.cpp`, `cpp/tests/test_uploads_endpoint.cpp`, `cpp/tests/test_refit_endpoint.cpp`

**Interfaces (produces):**
- `POST /uploads?...&name=<url-encoded>`
- `GET /jobs?page=&page_size=` (default 50, max 200) -> `{total, page, page_size, jobs:[{id,name,status,created_at,n_customers}]}`, newest first; `created_at` via `IsoUtcSql`
- `GET /jobs/{id}` adds `name: string`
- `std::string CleanJobName(std::string_view raw)`: drops control characters, trims, cuts to 120 bytes on a UTF-8 boundary, returns `""` for invalid UTF-8

- [ ] **Step 1: Failing tests** (follow each file's existing helpers and `ScopedJobCleanup`):
  - `CleanJobName("  Q3 sales\n") == "Q3 sales"`; `CleanJobName("   ") == ""`; `CleanJobName("\xff\xfe") == ""`; 100 copies of `"é"` gives exactly 120 bytes of whole characters.
  - Upload with `name=D%C3%A9cembre` -> `GET /jobs/{id}` name is `Décembre`.
  - Upload with no name, and a row inserted with `name` NULL -> name matches `^Forecast \d{4}-\d{2}-\d{2}$`.
  - `GET /jobs?page_size=2` after inserting three jobs: newest first, 2 returned, `total >= 3`; `page=0` -> 400.
  - Refit of a job named `A` -> `A (high precision)`.
- [ ] **Step 2: Build; confirm they fail.**
- [ ] **Step 3: Implement.** Append to `schema.sql`, with the other `jobs` statements (before the `forecast_results` ones, see LOCK ORDER) and no semicolons in comments: `ALTER TABLE jobs ADD COLUMN IF NOT EXISTS name TEXT;` plus `CREATE INDEX IF NOT EXISTS jobs_created_at_idx ON jobs (business_id, created_at DESC, id);`. Set `kSchemaVersion = 7` (leave `kMinWorkerSchemaVersion`), and update the pinned version and hash in `test_db.cpp` from the test's INFO output. Read paths use `COALESCE(name, 'Forecast ' || to_char(created_at AT TIME ZONE 'UTC','YYYY-MM-DD'))`.
- [ ] **Step 4: Build and run all C++ tests; all pass.**
- [ ] **Step 5: Commit** `feat(api): forecast names and GET /jobs`.

### Task 2: The "slipping away" segment

**Files:** Modify `cpp/src/api_routes.cpp`, `cpp/tests/test_summary_endpoint.cpp`, `cpp/tests/test_results_endpoint.cpp`

**Interfaces (produces):**
- `GET /jobs/{id}/summary` adds `slipping: {count, total_clv} | null` (null when `has_clv` is false)
- `GET /jobs/{id}/results?segment=slipping`; any other non-empty `segment` -> 400 `invalid segment`

Definition, written once as a SQL fragment used by both: `data_quality = 'ok' AND p_alive < 0.5 AND clv_point >= (SELECT percentile_cont(0.75) WITHIN GROUP (ORDER BY clv_point) FROM forecast_results WHERE job_id = $1::uuid AND data_quality = 'ok')`. A job without CLV matches nothing.

- [ ] **Step 1: Failing tests.** Eight `ok` rows with clv 10..80 and `p_alive` 0.2 for the rows worth 70 and 10, 0.5 for the row worth 80, 0.9 for the rest; one `insufficient_history` row with clv 999 and `p_alive` 0.1. Expect `slipping == {count:1,total_clv:70}`; `segment=slipping` returns only the 70 row with `total == 1`; no-CLV job gives `slipping: null` and `total == 0`; `segment=x` -> 400.
- [ ] **Step 2: Confirm they fail.**
- [ ] **Step 3: Implement.** The segment composes with the existing `quality`, search, sort and paging.
- [ ] **Step 4: All C++ tests pass.**
- [ ] **Step 5: Commit** `feat(api): slipping-away segment`.

### Task 3: Theme, shell and sidebar

**Files:** Create `frontend/src/lib/theme.css`, `frontend/src/lib/components/Sidebar.svelte`, `frontend/tests/sidebar.test.ts`. Modify `routes/+layout.svelte`, `lib/api.ts`, `lib/types.ts`, `tests/api.test.ts`

**Interfaces (produces):**
- `JobListItem {id: string; name: string; status: JobStatus; created_at: string; n_customers: number | null}`, `JobList {total: number; jobs: JobListItem[]}`
- `api.listJobs(page = 1): Promise<JobList>`; `JobInfo.name?: string`
- Global token variables and base styles for `button` (`.primary`), inputs, `.card`, `:focus-visible`

- [ ] **Step 1: Failing tests:** `listJobs` requests `/api/jobs?page=1&page_size=50`; the sidebar lists names as links to `/jobs/{id}` and marks the current one `aria-current="page"`; `running`, `queued` and `failed` show that word; a rejected `listJobs` shows "Past forecasts unavailable" and keeps "New forecast"; when a later load omits a job, it disappears; "Show older" appears when `total > jobs.length` and appends the next page.
- [ ] **Step 2: Run; fail.**
- [ ] **Step 3: Implement.** Reload in `afterNavigate`, and every 5 s while any listed job is queued or running. Below 800 px a "Menu" button with `aria-expanded` toggles the sidebar. `HelpTour` moves to the sidebar foot. After a delete, `RetentionPanel` must trigger a reload (go to `/`).
- [ ] **Step 4: `npm test` and `npm run check` pass.**
- [ ] **Step 5: Commit** `feat(frontend): dark theme and forecast sidebar`.

### Task 4: New forecast page

**Files:** Modify `routes/+page.svelte`, `lib/api.ts`, `lib/components/Dropzone.svelte`, `tests/upload-page.test.ts`, `tests/api.test.ts`

**Interfaces (produces):** `api.uploadCsv(file, fitMode, intervalMode, retention?, name?)`; appends `&name=` (URL encoded) only when non-blank.

- [ ] **Step 1: Failing tests:** choosing `q3_sales.csv` fills "Name" with `q3_sales`; an edited name is sent; "Advanced options" is a closed `<details>` holding Precision, Value range and Keep my file; submitting untouched sends `fit_mode=auto&interval_mode=auto` and no retention; the retention line reads "Your file is kept for the standard period." and follows the selection.
- [ ] **Step 2: Run; fail.**
- [ ] **Step 3: Implement.** Option labels: Precision `Automatic / Fast / High precision (slower)`; Value range `Automatic / Calibrated on your history / Model-based / None`; Keep my file `Standard period / 7 days / 30 days / 90 days / Delete after forecasting`. Keep the existing hints as help text under each control. Update the old retention-label assertions to the new labels.
- [ ] **Step 4: `npm test` and `npm run check` pass.**
- [ ] **Step 5: Commit** `feat(frontend): simpler new-forecast page`.

### Task 5: Tabs and "What to do"

**Files:** Create `lib/components/{Tabs,WhatToDo,ModelHealth}.svelte`, `tests/what-to-do.test.ts`. Modify `JobView.svelte`, `Dashboard.svelte` (becomes the Overview charts only), `SummaryTiles.svelte`, `CustomerTable.svelte`, `ExportBar.svelte`, `lib/types.ts`, `lib/api.ts`, `lib/format.ts`, and their tests

**Interfaces:**
- Consumes: `slipping`, `segment` (Task 2)
- Produces: `TabId = 'todo'|'overview'|'customers'|'health'` in `?tab=`; `JobSummary.slipping?: {count:number; total_clv:number} | null`; `ResultsQuery.segment?: 'slipping'`; `<WhatToDo summary jobId />`

`JobView` fetches the summary once and passes it to the tabs.

Copy (percent rounded to a whole number):
- Headline with value: `About {p} of your customers are still active. Their expected value totals {total_clv}.` Without: `About {p} of your customers are still active.` The first sentence uses mean P(alive). The value total covers repeat customers, so keep the existing "Total CLV covers…" caption beneath it.
- Slipping card: `{n} valuable customers may be slipping away` / `Worth {total}. Top quarter by value, less than 50% likely to still be active.` / link "See them" to `?tab=customers&segment=slipping`. Hidden when `slipping` is null, missing or count 0. Singular for 1.
- Trust card, from `pit`: calibrated -> `The forecast matched your past data`; not -> `The forecast did not match your past data well`; null -> `Not enough history to check the forecast`. Links to `?tab=health`.
- No currency symbol (the upload has none); use `formatMoney`.

- [ ] **Step 1: Failing tests:** the three trust states; card hidden for `slipping` null, absent and `count: 0`; no `0.00` anywhere when `has_clv` is false; `?tab=bogus` selects "What to do"; ArrowRight moves tab selection (`role="tab"`, `aria-selected`); `segment=slipping` is requested and shows a removable "Slipping away" chip; table heading is "Still active"; failed jobs still show the reason and `RetentionPanel`.
- [ ] **Step 2: Run; fail.**
- [ ] **Step 3: Implement.** Model health holds `PitCard`, `ParamsCard`, fit and interval method and notes, the refit button and `RetentionPanel`. Export sits on the Customers tab.
- [ ] **Step 4: `npm test` and `npm run check` pass.**
- [ ] **Step 5: Commit** `feat(frontend): forecast tabs with What to do`.

### Task 6: Charts, tour, end-to-end check and package

**Files:** Modify `lib/chartOptions.ts`, `lib/components/{Chart,Tutorial}.svelte`, `frontend/scripts/smoke.mjs`, `packaging/build_dist.ps1`, `CHANGELOG.md`, `frontend/README.md`, `tests/{chartOptions,tutorial}.test.ts`

**Interfaces (produces):** `build_dist.ps1 -Build <dir>` (default `cpp\build`).

- [ ] **Step 1: Failing test:** both chart option builders use bar colour `#e8b34b` and text colour `#8d95a3`. Update tutorial text assertions for the new names and tabs.
- [ ] **Step 2: Run; fail. Implement; `npm test` passes.**
- [ ] **Step 3: Extend smoke:** upload with `name=smoke`, find it in `GET /api/jobs`, assert `summary.slipping` and the `segment=slipping` total equal each other. Run api_server and worker from `D:\pareto\build` (same working directory) plus the frontend; smoke passes.
- [ ] **Step 4: Browser check:** screenshot new forecast, all four tabs, a failed job and a 390 px width; fix overflow, contrast and focus problems.
- [ ] **Step 5: Package:** `build_dist.ps1 -Build D:\pareto\build -Out D:\pareto\dist\ParetoNBD`; unzip elsewhere on D:, start it and load the sample. Leave the old Desktop zip in place.
- [ ] **Step 6: Commit** `feat: themed charts, updated tour, package from a chosen build folder`.
