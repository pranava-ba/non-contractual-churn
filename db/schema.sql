-- db/schema.sql
CREATE EXTENSION IF NOT EXISTS pgcrypto;  -- for gen_random_uuid()

CREATE TABLE IF NOT EXISTS businesses (
    id          UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    name        TEXT NOT NULL,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS jobs (
    id           UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    business_id  UUID NOT NULL REFERENCES businesses(id),
    status       TEXT NOT NULL CHECK (status IN ('queued','running','done','failed')),
    upload_path  TEXT NOT NULL,
    error_reason TEXT,
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    completed_at TIMESTAMPTZ
);

CREATE TABLE IF NOT EXISTS customers (
    id                    UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    business_id           UUID NOT NULL REFERENCES businesses(id),
    external_customer_id  TEXT NOT NULL,
    first_seen_job_id     UUID NOT NULL REFERENCES jobs(id),
    created_at            TIMESTAMPTZ NOT NULL DEFAULT now(),
    UNIQUE (business_id, external_customer_id)
);

CREATE TABLE IF NOT EXISTS forecast_results (
    id                  UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    job_id              UUID NOT NULL REFERENCES jobs(id),
    customer_id         UUID NOT NULL REFERENCES customers(id),
    expected_purchases  DOUBLE PRECISION NOT NULL,
    p_alive             DOUBLE PRECISION NOT NULL,
    clv_point           DOUBLE PRECISION NOT NULL,
    clv_lower           DOUBLE PRECISION NOT NULL,
    clv_upper           DOUBLE PRECISION NOT NULL,
    model_params        JSONB NOT NULL,
    created_at          TIMESTAMPTZ NOT NULL DEFAULT now(),
    data_quality        TEXT NOT NULL DEFAULT 'ok',
    UNIQUE (job_id, customer_id)
);

-- LOCK ORDER: ApplySchema runs this whole file in ONE transaction, and every ALTER TABLE takes
-- an ACCESS EXCLUSIVE lock that is held until the commit. The worker's result transaction locks
-- jobs (the foreign-key check of its customers/forecast_results inserts) before forecast_results,
-- so this file must also lock jobs first: every statement that touches jobs comes before the
-- forecast_results ALTER at the end of the file. Taking them the other way round can deadlock
-- against a worker that is writing results while an api_server starts up (only api_server
-- applies this file, and only when schema_version is older than the binary, see db.cpp).
-- NOTE: avoid the semicolon character in comments -- ApplySchema's statement splitter
-- (db.cpp) naively splits the whole file on that one character.

-- Seed the single-tenant bootstrap row (spec §4.4.1: "populated with a single row until
-- multi-tenancy ships"), with a fixed, well-known id so application code can hardcode it.
INSERT INTO businesses (id, name)
VALUES ('00000000-0000-0000-0000-000000000001', 'default')
ON CONFLICT (id) DO NOTHING;

-- Fit selection. fit_mode is what the user asked for (auto, fast or mcmc). fit_method is what
-- the worker actually used (amortized or mcmc, NULL until the job finishes). fit_note explains
-- a fallback (for example the high-precision refit could not run). source_job_id links a refit
-- job to the job it re-fits. mcmc_draws_path is the storage key of the saved posterior draws.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS fit_mode TEXT NOT NULL DEFAULT 'auto' CHECK (fit_mode IN ('auto','fast','mcmc'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS fit_method TEXT CHECK (fit_method IN ('amortized','mcmc'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS fit_note TEXT;
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS source_job_id UUID REFERENCES jobs(id);
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS mcmc_draws_path TEXT;

-- CLV interval selection. interval_mode is what the user asked for (auto, conformal, parametric
-- or none). interval_method is what the worker produced (conformal or parametric, NULL when no
-- interval was fitted). interval_note explains a fallback or a skipped interval.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS interval_mode TEXT NOT NULL DEFAULT 'auto' CHECK (interval_mode IN ('auto','conformal','parametric','none'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS interval_method TEXT CHECK (interval_method IN ('conformal','parametric'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS interval_note TEXT;

-- Job lifecycle. started_at is set when a worker claims a queued job (the claim is atomic, see
-- worker.cpp ProcessOneJob) and heartbeat_at is refreshed by that worker while it runs. The
-- worker's reaper fails a running job whose heartbeat is older than the lease, so a worker that
-- dies mid-job never leaves it running forever. n_customers is the cohort size counted by the
-- upload validation parse, used to refuse refits that could never run as MCMC.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS started_at TIMESTAMPTZ;
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS heartbeat_at TIMESTAMPTZ;
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS n_customers INTEGER;

-- At most one pending refit per source job, enforced by the database (the refit handler turns
-- a violation into its 409). Before the index can exist, any duplicates left by the old
-- check-then-insert race are resolved: one pending refit per source is kept (a running one
-- over a queued one, then the oldest) and the others are marked failed.
UPDATE jobs SET status = 'failed', error_reason = 'superseded by another pending refit',
       completed_at = now()
WHERE id IN (
    SELECT id FROM (
        SELECT id, row_number() OVER (PARTITION BY source_job_id
                                  ORDER BY (status = 'running') DESC, created_at, id) AS rn
        FROM jobs
        WHERE source_job_id IS NOT NULL AND status IN ('queued','running')
    ) ranked
    WHERE rn > 1
);
CREATE UNIQUE INDEX IF NOT EXISTS jobs_one_pending_refit ON jobs(source_job_id)
    WHERE source_job_id IS NOT NULL AND status IN ('queued','running');

-- requeued_at is when the worker's sweep last re-pushed a still-queued job onto Redis (a job
-- whose queue entry was lost: popped by a worker that died before claiming it, never pushed
-- because the API died between INSERT and RPUSH, or wiped by a Redis restart). It rate-limits
-- the sweep to one push per job per requeue interval.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS requeued_at TIMESTAMPTZ;

-- has_clv is whether the job produced real CLV figures (Gamma-Gamma fitted and the upload had an
-- amount column). The worker sets it in the same transaction that flips the job to done, so a
-- rolled-back job never has it. NULL for jobs finished before this column existed and for jobs
-- not done yet. The API treats a NULL on a done job as quality_counts.ok > 0.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS has_clv BOOLEAN;

-- pit_summary is the calibration diagnostic: a summary of the raw (pre-warp) randomized PITs
-- from the conformal interval backtest, as {"bins":[10 counts],"n":..,"ks":..,
-- "ks_critical_5pct":..}. Like has_clv it is written in the same transaction as the done flip.
-- NULL when the backtest did not run (interval mode parametric or none, no CLV, short history,
-- too few customers), for jobs not done, and for jobs finished before this column existed.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS pit_summary JSONB;

-- param_summary is the posterior summary of the Pareto/NBD population parameters from an MCMC fit,
-- {"r":{"mean","sd","lo","hi"},"alpha":{...},"s":{...},"beta":{...}} (lo and hi are the 5% and 95%
-- quantiles). Written in the same transaction as the done flip. NULL for an amortized fit (it has
-- no posterior), for jobs not done, and for jobs finished before this column existed.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS param_summary JSONB;

-- Retention (schema version 5, see retention.hpp). retention_mode is the user's choice at upload:
-- keep (the upload and the job's MCMC files stay for retention_days days after the job finished)
-- or delete (they are deleted as soon as it finished). files_expire_at is when they are due,
-- written by the statement that ends the job (done or failed), and files_deleted_at is when they
-- were deleted (the job row and its results stay). Rows from before this version read as keep
-- with no retention_days and no expiry: nothing of theirs is deleted unless the operator sets
-- PARETO_RESULTS_RETENTION_DAYS. Adding a column with a constant default rewrites no row.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS retention_mode TEXT NOT NULL DEFAULT 'keep' CHECK (retention_mode IN ('keep','delete'));
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS retention_days INTEGER CHECK (retention_days > 0);
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS files_expire_at TIMESTAMPTZ;
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS files_deleted_at TIMESTAMPTZ;
-- Deleting a job's upload first checks that no other job (a refit) still reads the same file.
CREATE INDEX IF NOT EXISTS jobs_upload_path_idx ON jobs (upload_path);

-- Forecast names (schema version 7). NULL reads as a dated default, so older rows and uploads
-- without a name need no backfill. The index serves GET /jobs, newest first.
ALTER TABLE jobs ADD COLUMN IF NOT EXISTS name TEXT;
CREATE INDEX IF NOT EXISTS jobs_created_at_idx ON jobs (business_id, created_at DESC, id);

-- Deleting a job (DELETE /jobs/{id} or the retention purge) deletes the customers it first saw.
-- Without this index that lookup scans the whole customers table. customers is locked after jobs
-- and before forecast_results, the order the worker's result transaction takes them in (see
-- LOCK ORDER above).
CREATE INDEX IF NOT EXISTS customers_first_seen_job_id_idx ON customers (first_seen_job_id);

-- Idempotent for databases where forecast_results already existed before this column was
-- added (CREATE TABLE IF NOT EXISTS above is a no-op against an existing table, so new
-- columns must also be added here). Values: ok (normal forecast), insufficient_history
-- (x==0 repeat purchases -- forecast computed but low-confidence), forecast_unavailable
-- (closed-form math could not be evaluated for this customer -- see worker.cpp),
-- clv_unavailable (forecast is fine but the Gamma-Gamma CLV is unusable for this customer:
-- posterior shape at or below 1, or a repeat customer whose mean spend is not positive --
-- clv columns hold 0.0 placeholders, see worker.cpp). Kept after every jobs statement (see
-- LOCK ORDER above).
-- NOTE: avoid the semicolon character anywhere in this comment block, even spelled out or
-- quoted -- ApplySchema's statement splitter (db.cpp) naively splits the whole file on
-- that one character, with no awareness of comments or string literals.
ALTER TABLE forecast_results ADD COLUMN IF NOT EXISTS data_quality TEXT NOT NULL DEFAULT 'ok';

-- forecast_results is only indexed by (job_id, customer_id), so every foreign-key check made
-- when a customers row is deleted (a retention sweep, or a test cleaning up after itself)
-- would scan the whole table once per deleted customer. Also after every jobs statement (see
-- LOCK ORDER above).
CREATE INDEX IF NOT EXISTS forecast_results_customer_id_idx ON forecast_results (customer_id);

-- Export key (schema version 3). GET /jobs/{id}/export.csv lists a job's results ordered by the
-- customer's external id, one keyset page at a time. With that id only in customers, every page
-- had to join and sort the job's whole result set (in practice a scan of both tables). So each
-- result row also carries a copy of its customer's external_customer_id, written by the worker
-- in the same statement that upserts the customer, and the index below makes every page one
-- index range scan of page-size rows. The copy never changes (customers.external_customer_id
-- is never updated to a different value). Metadata-cheap only: adding a nullable column without
-- a default rewrites no row. Rows written before this column existed stay NULL here and are
-- filled afterwards, in small batches outside this transaction, by api_server's background
-- backfill (BackfillExportKeys in db.cpp). Until a job has no NULL left, its export uses the
-- older join-based page query. The column stays nullable for good. Also after every jobs
-- statement (see LOCK ORDER above).
ALTER TABLE forecast_results ADD COLUMN IF NOT EXISTS external_customer_id TEXT;
CREATE INDEX IF NOT EXISTS forecast_results_export_idx
    ON forecast_results (job_id, external_customer_id, customer_id);

-- Schema version 4: the rows still waiting for their export key, and only those (empty, a single
-- page, once the backfill is done). It answers "does any row / this job's rows still lack the
-- key" without a table scan (api_server's backfill start-up check and the export's per-job
-- probe) and lets the backfill visit only the rows it has to fill.
CREATE INDEX IF NOT EXISTS forecast_results_missing_export_key_idx
    ON forecast_results (job_id, customer_id) WHERE external_customer_id IS NULL;

-- One export page: the next p_limit result rows of job p_job after the key (p_after_external_id,
-- p_after_customer), in export order. The function exists for its SET clause: with sorting priced
-- out, the only plan left is the ordered range scan of forecast_results_export_idx, touching
-- p_limit index entries whatever the statistics say (a job is usually exported before autovacuum
-- has analyzed it, and the planner then picked a bitmap scan plus sort of the job's remaining
-- rows). A SET clause also keeps the function from being inlined, so the setting really applies.
-- One plain statement per page (no per-page transaction, which Drogon's pool would serve ahead of
-- every other waiting query). Only used for jobs without NULL export keys.
-- WARNING: no semicolon allowed in this body or in these comments: ApplySchema splits on it.
CREATE OR REPLACE FUNCTION pareto_export_page(p_job UUID, p_after_external_id TEXT,
                                              p_after_customer UUID, p_limit INTEGER)
RETURNS TABLE (out_external_id TEXT, out_customer_id TEXT,
               out_expected_purchases DOUBLE PRECISION, out_p_alive DOUBLE PRECISION,
               out_clv_point DOUBLE PRECISION, out_clv_lower DOUBLE PRECISION,
               out_clv_upper DOUBLE PRECISION, out_data_quality TEXT)
LANGUAGE sql STABLE
SET enable_sort = off
AS $pareto_export_page$
    SELECT fr.external_customer_id, fr.customer_id::text, fr.expected_purchases, fr.p_alive,
           fr.clv_point, fr.clv_lower, fr.clv_upper, fr.data_quality
    FROM forecast_results fr
    WHERE fr.job_id = p_job
      AND (fr.external_customer_id, fr.customer_id) > (p_after_external_id, p_after_customer)
    ORDER BY fr.external_customer_id, fr.customer_id
    LIMIT p_limit
$pareto_export_page$;

-- schema_version holds one row: the version of this file last applied (kSchemaVersion in
-- db.hpp, bumped whenever this file changes). ApplySchema reads it with a plain SELECT and runs
-- none of the DDL above when the database is already current, so a routine api_server start
-- takes no ACCESS EXCLUSIVE lock. It writes the row itself, in the same transaction as the rest
-- of this file. The worker refuses to start while the recorded version is older than its own.
-- min_worker_version (schema version 3) is the oldest worker schema version that may still run
-- against this database: ApplySchema raises it to kMinWorkerSchemaVersion in the same
-- transaction, and a worker built for an older schema stops claiming jobs (they stay queued).
CREATE TABLE IF NOT EXISTS schema_version (
    id       INTEGER PRIMARY KEY CHECK (id = 1),
    version  INTEGER NOT NULL
);
ALTER TABLE schema_version ADD COLUMN IF NOT EXISTS min_worker_version INTEGER NOT NULL DEFAULT 0;
