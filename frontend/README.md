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
`X-Pareto-Client: ui` on refits; the proxy adds that header to same-origin requests only.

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
