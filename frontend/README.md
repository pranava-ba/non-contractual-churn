# CLV Forecasts — frontend

SvelteKit app for the CLV/churn forecasting service: upload a transaction-log CSV, watch the job,
explore the cohort dashboard and per-customer table, export the forecasts.

## Run it (development)

From the repo root, start the backing services and API:

    docker compose up -d                       # Postgres + Redis
    cpp/build/api_server                       # Drogon API on :8080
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

### API server settings (`api_server`)

- `PARETO_API_HOST` (default `127.0.0.1`) / `PARETO_API_PORT` (default `8080`): the listen address.
  The host must be an IP literal (`127.0.0.1`, `0.0.0.0`, `::1`): host names are not resolved.
- `PARETO_MAX_CONCURRENT_UPLOADS` (default 4): uploads validated at once (429 beyond). A value
  that is not a positive integer falls back to 4 and is reported on stderr.
- `PARETO_DB_CONN`, `PARETO_REDIS_URI` (both binaries): the Redis URI is
  `redis://[[user]:password@]host[:port]` with an IP host (IPv6 in brackets, `redis://[::1]:6379`),
  a port in 1-65535 and a percent-encoded password (`@` as `%40`, `:` as `%3A`, `%` as `%25`).
  An invalid URI (including a host name such as `localhost` instead of an IP) is reported on
  stderr and the binary exits 1; logged URIs never show the password.
- `PARETO_LOG_LEVEL` (`api_server`, default `info`): `trace`, `debug`, `info`, `warn` or `error`
  in any letter case. Any other value is reported on stderr and `info` is used.

### CSV export (`GET /jobs/{id}/export.csv`)

- **Failure contract.** The export is streamed, so its `200` header is sent before all rows are
  read. If the database fails after that, the transfer is cut short: the chunked body ends without
  its terminating chunk and the connection is closed, so curl, browsers and `fetch()` report a
  failed download rather than a complete file. (HTTP/1.0 clients, which get an unframed body, see
  a last line `#ERROR: export interrupted, please download again` instead.) The export response
  always closes its connection, although an HTTP/1.1 response says `connection: keep-alive`
  (Node's fetch would otherwise accept a cut-short body); a pooling client may occasionally try
  to reuse that socket before noticing the close, and that one follow-up request then fails.
- **Cost.** Rows are read in keyset pages of 10,000, and each page is a fresh query that re-scans
  the job's results (the sort key lives in `customers`, so no index serves the page order); the
  total work therefore grows with (rows x pages). That is fine up to hundreds of thousands of
  customers per job; beyond that, a server-side cursor (one scan for the whole export) is the
  follow-up. This is a known characteristic, not a bug.

## Tests

    npm test                                   # unit + component tests (no backend needed)
    npm run check                              # svelte-check / TypeScript
    node scripts/smoke.mjs                     # live end-to-end check (needs the stack above)

## Production build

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
- `src/lib/chartOptions.ts` + `components/Chart.svelte` — ECharts histograms
- `src/lib/server/proxy.ts` + `src/hooks.server.ts` — the `/api` proxy
- `src/routes/+page.svelte` — upload · `src/routes/jobs/[id]/+page.svelte` — status → dashboard

## Known gaps

- No PIT/calibration diagnostic: it needs a held-out future, which production uploads do not have.
- CLV intervals are shown only when the API reports them (`has_clv_interval`); the worker does not
  yet fit a conformal interval, so today the table shows point CLV only.
