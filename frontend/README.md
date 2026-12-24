# CLV Forecasts — frontend

SvelteKit app for the CLV/churn forecasting service: upload a transaction-log CSV, watch the job,
and read the results in four tabs (What to do, Overview, Customers, Model health). Past
forecasts are listed in the sidebar (`GET /jobs`).

## Endpoints the UI uses for names, the list and the slipping filter

- `POST /uploads?name=<text>` names the forecast (cleaned and cut to 120 bytes of UTF-8). Without
  a name it is listed as `Forecast <date>`.
- `GET /jobs?page=&page_size=` lists forecasts, newest first (`page_size` default 50, at most 200).
- `GET /jobs/{id}/summary` has `slipping: {count, total_clv}` (or `null` when there are no value
  figures): customers in the top quarter by value who are under 50% likely to still be active.
- `GET /jobs/{id}/results?segment=slipping` returns just those customers.

## Run it (development)

From the repo root, start the backing services and API:

    docker compose up -d                       # Postgres + Redis (no Docker? see
                                               #  ../docs/forecasting_service.md)
    cpp/build/api_server                       # Drogon API on :8080 (start it first: it applies the schema)
    cpp/build/worker                           # job worker (run from the same directory as api_server —
                                               #  both read uploads from ./data/uploads)

Then, from `frontend/`:

    npm install
    npm run dev                                # http://localhost:5173

The browser only calls its own origin under `/api/*`; the server forwards to the Drogon API
(`API_BASE_URL`, default `http://127.0.0.1:8080`, where `api_server` listens by default). The API
has no CORS support by design. It requires `Content-Type: text/csv` on uploads and
`X-Pareto-Client: ui` on refits; the proxy adds that header to same-origin requests only. A
request is same-origin when the browser's `Sec-Fetch-Site` says `same-origin` or `none`; only when
that header is absent (older browsers, curl) is the `Origin` header compared with the request's
own origin instead.

### Schema and upgrades

Only `api_server` applies `db/schema.sql`, at startup, and only when the database's
`schema_version` is older than the binary's (a routine restart runs no DDL). If a table is busy (a 5 s lock
timeout per attempt) it retries 6 times over about a minute and then exits with a message. The worker never applies the schema: it
refuses to start ("schema is out of date ... start api_server first") until the database is at its
version. **Upgrade order:** stop all old workers, start the new `api_server`, then start the new
workers.

**Mixed versions (schema version 3).** `schema_version` also records `min_worker_version`, the oldest
worker schema version allowed to run (raised, never lowered, by each `api_server` that applies the
schema). A worker re-reads it before claiming jobs, at most every 30 s, and while it is too old (or the
database is older than the worker) it claims nothing and logs the reason at every check, so jobs stay
queued instead of failing. Binaries built for schema version 2 predate this guard: for the v2 -> v3
upgrade the order above is required (a v2 worker left running would write results without the export
key).

**v3/v4 migration and backfill.** Applying the schema (version 4; the v3 parts are the same) only
adds the nullable column `forecast_results.external_customer_id`, the index
`forecast_results_export_idx`, the page function `pareto_export_page` and the partial index
`forecast_results_missing_export_key_idx` (the rows still lacking the key, empty once the backfill
is done: the start-up and per-job "any key missing?" probes read one index page). It rewrites no
row. Building the index holds a SHARE lock on `forecast_results`, which blocks result writes but not
reads. Measured: 0.6 s for 325,000 rows, 2.5 s for 2,000,000 rows. Rows written before v3 then get
their key from `api_server`'s background backfill after it starts listening. The backfill runs in
batches of 5,000 rows, short autocommit statements with 50 ms pauses, and it resumes after a restart.
Measured: about 19,000 rows/s, 106 s for 2,000,000 rows. Until a job's rows are all filled, its
export uses the older join-based page query, with identical bytes. **Very large tables:** before
upgrading, run `CREATE INDEX CONCURRENTLY forecast_results_export_idx ON forecast_results (job_id,
external_customer_id, customer_id)` by hand. It cannot run inside a transaction and blocks no
writes. Then the schema apply only adds the column and finds the index already there.
**Cost of the new key:** on a 1,000,000-row table the column and index add 118 MB (328 -> 446 MB;
heap +12 MB, index 106 MB). Inserting a 100,000-row job in 5,000-row statements takes about 17%
longer (3.0 s -> 3.5 s).

**Database privilege.** To apply the schema, `api_server`'s role needs the `TEMPORARY` privilege
on the database. PUBLIC has it by default, so this only matters if you revoked it. Each schema
statement runs through a temporary PL/pgSQL function, `pg_temp.pareto_try_exec`, which reports
the server's SQLSTATE. That is how a lock timeout (55P03) is recognised in any `lc_messages`
language. Without the privilege, `api_server` exits with "schema apply needs the TEMPORARY
privilege on the database". If revoking it is your policy, grant it to that role only:
`GRANT TEMPORARY ON DATABASE <db> TO <role>`.

### Settings shared by both binaries

- `PARETO_DB_CONN`: libpq connection string (default: the dev compose DSN). Its host may be a
  host name.
- `PARETO_REDIS_URI`: `redis://[[user]:password@]host[:port]` (default `redis://127.0.0.1:6379`).
  The host must be an IP literal (IPv6 in brackets, `redis://[::1]:6379`): Redis host names are
  not resolved. The port must be in 1-65535, and the password percent-encoded (`@` as `%40`, `:`
  as `%3A`, `%` as `%25`). An invalid URI (including a host name such as `localhost`) is reported
  on stderr and the binary exits 1. Logged URIs never show the password.
- `PARETO_UPLOAD_DIR` (default `./data/uploads`, resolved to an absolute path and created if
  missing): where uploads are stored. **Both binaries must resolve it to the same directory**: the
  API writes the CSV, the worker reads it. Each binary exits 1 if it is not a writable directory.

### API server settings (`api_server`)

- `PARETO_API_HOST` (default `127.0.0.1`) / `PARETO_API_PORT` (default `8080`): the listen address.
  The host must be an IP literal (`127.0.0.1`, `0.0.0.0`, `::1`): host names are not resolved.
- `PARETO_MAX_CONCURRENT_UPLOADS`: uploads validated at once (429 beyond). Default: IO threads - 1,
  at least 1 and at most 4, so one IO thread always stays free for `/healthz` and polling. A value
  that is not a positive integer falls back to that default and is reported on stderr.
- `PARETO_LOG_LEVEL` (`api_server` only, default `info`): `trace`, `debug`, `info`, `warn` or
  `error` in any letter case. Any other value is reported on stderr and `info` is used.
- `PARETO_NBD_SCHEMA_PATH`: where `db/schema.sql` is, for a binary deployed away from the source
  tree.

### Worker settings (`worker`)

- `PARETO_FAST_WORKERS` (default 2) / `PARETO_SLOW_WORKERS` (default 1): lane threads, each clamped
  to 1-16. The slow lane (MCMC fits, refits, mid-sized auto uploads) cannot be disabled.
- `PARETO_HEARTBEAT_S` (default 30, 1-3600): how often a running job's heartbeat is refreshed.
- `PARETO_JOB_LEASE_S` (default 120, 1-86400): a running job with no heartbeat for this long is
  failed by the reaper. Keep it at least 3x the heartbeat (a warning is logged otherwise).
- `PARETO_REQUEUE_AFTER_S` (default 180, 1-86400): how long a queued job may be missing from both
  Redis queues before the reaper re-pushes it.
- `PARETO_MCMC_TIMEOUT_S` (default 600, capped at 86400): wall-clock limit of one MCMC fit. On
  timeout the job falls back to the fast estimator, with a note.
- `PARETO_PYTHON` (default `python`) / `PARETO_MCMC_CLI` (default `<repo>/src/mcmc_cli.py`): the
  interpreter and script the MCMC fit runs.
- `PARETO_LOG_LEVEL` does not apply to the worker.

### Building on Linux

`ingest` uses the C++20 `<chrono>` calendar types (`year_month_day`), so it needs GCC >= 11 or
libc++ >= 17 (MSVC 2022 works).

### CSV export (`GET /jobs/{id}/export.csv`)

- **Failure contract.** The export is streamed, so its `200` header is sent before all rows are
  read. If the database fails after that, the transfer is cut short: the chunked body ends without
  its terminating chunk and the connection is closed, so curl, browsers and `fetch()` report a
  failed download rather than a complete file. (HTTP/1.0 clients, which get an unframed body, see
  a last line `#ERROR: export interrupted, please download again` instead.) The export response
  always closes its connection, although an HTTP/1.1 response says `connection: keep-alive`
  (Node's fetch would otherwise accept a cut-short body); a pooling client may occasionally try
  to reuse that socket before noticing the close, and that one follow-up request then fails.
- **Cost.** Rows are read in keyset pages of 10,000. Each result row carries a copy of its
  customer's external id (schema version 3) and the index `forecast_results (job_id,
  external_customer_id, customer_id)` serves the page order, so every page is one index range scan
  of 10,000 entries whatever the job or table size. Measured on a 100,000-row job in a table of
  425,000 results: 5-9 ms and about 270-500 buffers per page (first, middle and last page alike),
  where each page used to scan both whole tables (46-100 ms, about 20,000 buffers). The whole
  export took 0.39-0.44 s instead of 1.7 s, with byte-identical output. A job that still has rows
  from before schema version 3 (key not yet backfilled) is exported with the older join-based page
  query: same bytes, but the cost of each page grows with the job.
- **Never starves the server.** Every export (HTTP/1.1 and HTTP/1.0) fetches its pages with
  asynchronous queries, one plain statement per page on a pooled connection. Even the job lookup is
  asynchronous. It pauses while the client has not drained 1 MiB, so a slow client costs bounded
  memory (+4 MB peak for a 300 KB/s download). No IO thread ever waits on the database. During a
  100,000-row export other requests took at most 33 ms (they used to stall up to 1.1 s on the
  export's IO thread). With every page query slowed to 300 ms they still took at most about 0.4 s
  (one page query ahead of them on the test server's single connection).
- **Response headers.** The response head is a pass-through response: `content-type`,
  `connection`, `date`, and for HTTP/1.1 `transfer-encoding: chunked` (no `server` header). The
  body follows on the same connection. A `HEAD` request gets the head with no body.
- **Never a complete-looking wrong file.** The job's result rows are counted when the export starts;
  if a different number was sent (results purged or added mid-export), the download fails as above.

## Tests

    npm test                                   # unit + component tests (no backend needed)
    npm run check                              # svelte-check / TypeScript
    node scripts/smoke.mjs                     # live end-to-end check (needs the stack above)

The C++ tests (`cpp/build/unit_tests`) need the compose Postgres and Redis. The tests tagged
`[i18n]` also need a second, opt-in Postgres. They prove that schema-apply lock timeouts are
recognised when the server writes its messages in German:

    docker compose --profile i18n up -d postgres-i18n

- **Image:** Debian `postgres:16`, because the alpine dev image has no translations.
- **Locale:** `lc_messages=de_DE.UTF-8`.
- **Data:** kept in tmpfs and discarded when the container stops.
- **Port:** `127.0.0.1:5433`.
- **Connection:** the tests use `PARETO_TEST_I18N_DB_CONN`, which defaults to the dev credentials on
  port 5433.

A plain `docker compose up -d` neither starts nor pulls it. Without it, the two `[i18n]` tests skip
with a message saying how to start it. They also skip if the server answers in English.

## Production build

**Node version.** `package.json` declares `node >= 20.18.1`: the proxy sends each CSV export
through a private single-connection undici 7 `Agent` (so the connection the API closes after an
export is never reused by another request), and undici 7 requires Node >= 20.18.1. The export
request uses undici's own `fetch` together with that `Agent`, not Node's built-in `fetch`, so the
two always come from the same undici version whatever undici the Node release bundles. Other
requests use the built-in `fetch`. Only Node 24 has been exercised here.

    npm run build
    API_BASE_URL=http://api:8080 npm start     # sets BODY_SIZE_LIMIT=100M via cross-env

Environment variables:

- `API_BASE_URL` — where the proxy forwards `/api/*` (default `http://127.0.0.1:8080`).
- `BODY_SIZE_LIMIT` — max request body adapter-node accepts. `npm start` sets it to `100M` through
  `cross-env`, so it works the same in cmd.exe, PowerShell and POSIX shells. It matters: adapter-node
  rejects bodies over 512 KB by default, which would reject real uploads (the API accepts up to
  100 MB). If you run `node build` directly, set `BODY_SIZE_LIMIT=100M` yourself.
- `ORIGIN` (and, as applicable, `PROTOCOL_HEADER` / `HOST_HEADER`) — needed when the production
  build runs behind a TLS-terminating or host-rewriting reverse proxy: set `ORIGIN` to the public
  URL (e.g. `https://clv.example.com`), or tell adapter-node which forwarded headers carry the
  real protocol/host (e.g. `PROTOCOL_HEADER=x-forwarded-proto HOST_HEADER=x-forwarded-host`).
  Otherwise SvelteKit sees the internal URL (e.g. `http://app:3000`) as the request origin, so
  for a client that sends no `Sec-Fetch-Site` the proxy's `Origin` comparison fails and refits
  are refused (403), and SvelteKit's own cross-site form check can misfire the same way.

## Layout

- `src/lib/api.ts` — typed client for the Drogon endpoints · `src/lib/types.ts` — API types
- `src/lib/csvHeader.ts` — client-side header validation · `src/lib/poller.ts` — job polling
- `src/lib/chartOptions.ts` + `components/Chart.svelte` — ECharts histograms · `components/PitCard.svelte` — PIT calibration card (histogram + KS verdict)
- `src/lib/server/proxy.ts` + `src/hooks.server.ts` — the `/api` proxy
- `src/routes/+page.svelte` — upload · `src/routes/jobs/[id]/+page.svelte` — status → dashboard

## Known gaps

- The calibration check describes the fast estimator fitted on the earlier window, so for MCMC-fitted jobs it
  reflects calibration of the model family on your data, not of that exact fit.
- The CLV range is shown only when the API reports it (`has_clv_interval`): it is absent when the CLV
  range is set to none, the upload has no spend data, or the interval could not be computed.
