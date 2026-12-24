# The forecasting app

A Windows app around the Pareto/NBD model: upload a CSV of purchases and get, for every customer,
the chance they are still active, the purchases to expect over the next 52 weeks and their lifetime
value (CLV), with a check of how well the forecasts hold up on your own history.

![What to do tab](images/app-what-to-do.png)

## Using it

[Download ParetoNBD-win64.zip](https://github.com/pranava-ba/non-contractual-churn/releases/download/app-v0.1.0/ParetoNBD-win64.zip), unzip it and double-click `ParetoNBD.exe`. The zip contains its own database,
job queue, web server and Python, so nothing else needs installing. **Quit app** (bottom of the
left-hand list), or closing the black window, stops the app. Data is stored in `%LOCALAPPDATA%\ParetoNBD`.

The CSV needs a header row with `customer_id`, `transaction_date` and, optionally, `amount`. Without
`amount` there are no value figures.

Nine sample datasets are built in, under "Try the sample data": five real public logs and four
made-up shops. Their sources and licences are listed in
`frontend/static/samples/SOURCES.txt`; the Brazilian marketplace data is not for commercial use.

Past forecasts are listed on the left. Each has four tabs:

| Tab | What it shows |
|---|---|
| What to do | The headline numbers, who may be slipping away and whether to trust the forecast |
| Overview | Totals and distributions |
| Customers | Every customer, with search, sorting and the "slipping away" filter |
| Model health | How the forecast was fitted, the calibration check, and deleting the data |

"Slipping away" means a customer in the top quarter by value who is less than 50% likely to still
be active. It is a description, not a claim that an offer would change what they do.

"Download all customers (CSV)" always exports every customer, not the filtered list.

![Customers who may be slipping away](images/app-customers.png)

## Limits

- There is no login: anyone who can open the app sees every forecast. The packaged app listens on
  `127.0.0.1` only, so that means people using this computer.
- The program is not code-signed, so antivirus software may ask about it.

## Parts

| Part | Where | Job |
|---|---|---|
| `api_server` | `cpp/` | HTTP API, applies the database schema |
| `worker` | `cpp/` | Fits the models and writes results |
| Web interface | `frontend/` | SvelteKit; see [its README](https://github.com/pranava-ba/non-contractual-churn/blob/main/frontend/README.md) |
| PostgreSQL, Redis | portable or Docker | Storage and job queue |

## API

| Request | Does |
|---|---|
| `GET /healthz` | Liveness |
| `POST /uploads` | Start a forecast from a CSV body (`Content-Type: text/csv`); options `name`, `fit_mode`, `interval_mode`, `retention`, `retention_days` |
| `GET /jobs` | List forecasts, newest first |
| `GET /jobs/{id}` | Status of one forecast |
| `GET /jobs/{id}/summary` | Totals, distributions and the slipping-away count |
| `GET /jobs/{id}/results` | Per-customer rows; `segment=slipping` filters |
| `GET /jobs/{id}/export.csv` | All rows as CSV |
| `POST /jobs/{id}/refit` | Refit with the high-precision sampler |
| `DELETE /jobs/{id}` | Delete a forecast and its data |

Refit and delete also need the header `X-Pareto-Client: ui`, which the web interface adds for its
own requests.

## Building from source

See the "Forecasting service" sections of the repository README for the C++ build and for packaging
the zip.

## Running without Docker

For development. `docker compose up -d` is the shorter way if you have Docker.

Download `pg.zip` and `redis.zip` from the addresses listed at the top of
`packaging/build_dist.ps1`. Extract `pg.zip` into `C:\pnbd-dev` (it creates `pgsql\`) and
`redis.zip` into `C:\pnbd-dev\redis`. Then, in PowerShell, once:

```powershell
$pg = 'C:\pnbd-dev\pgsql\bin'
& $pg\initdb.exe -D C:\pnbd-dev\pgdata -U postgres -A trust -E UTF8 --no-locale
& $pg\pg_ctl.exe -D C:\pnbd-dev\pgdata -l C:\pnbd-dev\pg.log -o "-p 5432 -c listen_addresses=127.0.0.1" start
& $pg\psql.exe -h 127.0.0.1 -p 5432 -U postgres -c "CREATE ROLE pareto_nbd LOGIN SUPERUSER PASSWORD 'pareto_nbd_dev'"
& $pg\createdb.exe -h 127.0.0.1 -p 5432 -U postgres -O pareto_nbd pareto_nbd
```

Each time you work, start both, then run `api_server`, `worker` and the web interface:

```powershell
& C:\pnbd-dev\pgsql\bin\pg_ctl.exe -D C:\pnbd-dev\pgdata -l C:\pnbd-dev\pg.log -o "-p 5432 -c listen_addresses=127.0.0.1" start
Start-Process C:\pnbd-dev\redis\redis-server.exe -ArgumentList '--port 6379 --bind 127.0.0.1'
```

`-A trust` lets any local user connect without a password, so use it for development only.

This Redis is version 5: the one test that needs `LPOS` (Redis 6) fails on it, and the service
itself falls back to `LRANGE`. The German-language database tests are skipped without Docker.
