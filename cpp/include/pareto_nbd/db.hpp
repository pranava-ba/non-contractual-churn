#pragma once
#include <drogon/orm/DbClient.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <ostream>
#include <string>

namespace pareto_nbd {

// Local dev connection string, matching docker-compose.yml's postgres service (Task 1). The
// test binary always uses it; the api_server and worker binaries use DbConnStringFromEnv().
inline const std::string kTestConnString =
    "host=127.0.0.1 port=5432 dbname=pareto_nbd user=pareto_nbd password=pareto_nbd_dev";

// The Postgres DSN for api_server and worker: PARETO_DB_CONN when set and non-empty, else the
// dev default kTestConnString (which only works against the loopback dev compose stack).
std::string DbConnStringFromEnv();

inline const std::string kDefaultBusinessId = "00000000-0000-0000-0000-000000000001";

// Name of the partial unique index in db/schema.sql that allows at most one queued/running refit
// per source job. The refit handler recognises its violation by this name.
inline constexpr const char* kPendingRefitIndex = "jobs_one_pending_refit";

// Connects synchronously (a short-timeout attempt) so callers can detect "Postgres isn't
// running" up front and SKIP their test, rather than hanging on Drogon's async retry loop.
// Returns nullptr on failure instead of throwing -- this is a reachability probe, not a
// runtime connection (the returned DbClientPtr, once obtained, is used for real async calls).
// pool_size is the number of Postgres connections in the client's pool: 1 (the default) is
// right for the single-threaded worker and the tests; api_main.cpp passes its event-loop
// thread count so concurrent request handlers don't all serialize on one connection.
drogon::orm::DbClientPtr ConnectDb(const std::string& conn_str, size_t pool_size = 1);

// The schema version this binary's db/schema.sql produces, recorded in the single-row table
// schema_version once the file has been applied. BUMP IT WHENEVER db/schema.sql CHANGES
// (test_db.cpp pins the file's content to this number and fails until both are updated).
// 2: jobs.pit_summary. 3: forecast_results.external_customer_id + the export index, and
// schema_version.min_worker_version. 4: the export key's final shape -- nullable column,
// pareto_export_page, forecast_results_missing_export_key_idx (an interim, never released v3
// had a NOT NULL column and no page function, and a database that applied it would never have
// re-applied a changed v3 file). 5: retention -- jobs.retention_mode, retention_days,
// files_expire_at, files_deleted_at, and the indexes jobs_upload_path_idx and
// customers_first_seen_job_id_idx. 6: jobs.param_summary (MCMC posterior summary).
// 7: jobs.name and jobs_created_at_idx (GET /jobs).
inline constexpr int kSchemaVersion = 7;

// The oldest worker schema version that may run against a database this binary has migrated.
// ApplySchema raises schema_version.min_worker_version to it (never lowers it). 3: a worker built
// for version 2 writes result rows without forecast_results.external_customer_id. It stays 3 for
// schema version 4: v4 only adds a function and an index that workers never use, and a v3-built
// worker writes exactly the rows v4 expects, so v3 workers remain compatible with a v4 database.
// It also stays 3 for schema version 5: an older worker never reads or writes the retention
// columns, so the job and result rows it writes are exactly what v5 expects. It does not enforce
// retention (no immediate deletion, no files_expire_at), but nothing is lost: the retention sweep
// of any v5 worker also picks up finished jobs without files_expire_at (a 'delete' job at once, a
// 'keep' job at completed_at + retention_days), so the user's choice is applied as soon as one
// v5 worker runs. Raising the minimum would instead stop every older worker from processing any
// job during a rolling upgrade.
inline constexpr int kMinWorkerSchemaVersion = 3;

// schema_version's row: version and min_worker_version (both 0 when the table, the row or the
// min_worker_version column does not exist yet). Plain SELECTs only. Throws on a database error.
struct SchemaVersions {
    int version = 0;
    int min_worker_version = 0;
};
SchemaVersions ReadSchemaVersions(drogon::orm::DbClientPtr db);

// Whether a worker built for schema `worker_version` may claim jobs on a database at
// `versions`: the database is at least that new, and it does not require a newer worker
// (versions.min_worker_version <= worker_version). WorkerSchemaIncompatibility gives the reason
// to log ("" when compatible).
bool WorkerSchemaCompatible(const SchemaVersions& versions, int worker_version);
std::string WorkerSchemaIncompatibility(const SchemaVersions& versions, int worker_version);

// Where BackfillExportKeys continues: the last (job_id, customer_id) key it handled (the nil
// uuid pair to start from the beginning).
struct ExportKeyBackfillCursor {
    std::string job_id = "00000000-0000-0000-0000-000000000000";
    std::string customer_id = "00000000-0000-0000-0000-000000000000";
};
struct ExportKeyBackfillProgress {
    int64_t rows_scanned = 0;  // rows still lacking the key that the batches visited
    int64_t rows_updated = 0;
    int batches = 0;
    bool complete = false;  // the cursor reached the end of forecast_results
};
// Fills forecast_results.external_customer_id (NULL in rows written before schema version 3)
// from customers, after `cursor`, in batches of batch_rows rows in (job_id, customer_id) order.
// Each batch is one short autocommit statement over a range of the partial index
// forecast_results_missing_export_key_idx, so it visits only rows that still lack the key, with
// `pause` between batches. Stops after max_batches batches (0: no limit), when *stop
// becomes true, or at the end of the table (complete). Advances `cursor`, so a later call
// resumes where this one stopped. Idempotent: a row already filled is never written again.
// Progress lines go to `log` when it is not null. Throws on a database error.
ExportKeyBackfillProgress BackfillExportKeys(drogon::orm::DbClientPtr db,
                                             ExportKeyBackfillCursor& cursor, int batch_rows,
                                             int max_batches = 0,
                                             std::chrono::milliseconds pause =
                                                 std::chrono::milliseconds(0),
                                             const std::atomic<bool>* stop = nullptr,
                                             std::ostream* log = nullptr);
// Whether any result row still lacks its export key: one probe of the (normally empty) partial
// index forecast_results_missing_export_key_idx.
inline constexpr const char* kMissingExportKeyProbeSql =
    "SELECT EXISTS (SELECT 1 FROM forecast_results WHERE external_customer_id IS NULL) AS pending";
// The export's start-up probe ($1: job id): the job's status, and whether any of its result rows
// still lacks the export key (a range of the same partial index).
inline constexpr const char* kExportJobProbeSql =
    "SELECT j.status, EXISTS (SELECT 1 FROM forecast_results fr WHERE fr.job_id = j.id "
    "AND fr.external_customer_id IS NULL) AS legacy FROM jobs j WHERE j.id = $1::uuid";

// api_server's background job (started once the listener is up): returns at once when no row
// needs the export key (one EXISTS probe), else runs BackfillExportKeys from the start in
// batches of 5000 rows with 50 ms pauses until complete or *stop. A database error is logged and
// retried after 30 s. Never throws.
void RunExportKeyBackfill(drogon::orm::DbClientPtr db, const std::atomic<bool>& stop,
                          std::ostream& log);

// The version recorded in schema_version, or 0 when that table or its row does not exist yet
// (a database set up before versioning, or a brand-new one). Plain SELECTs only: takes no lock
// that waits behind a running transaction. Throws on a database error.
int CurrentSchemaVersion(drogon::orm::DbClientPtr db);

// Whether the database is at least at kSchemaVersion. The worker refuses to start otherwise:
// only api_server applies the schema, so a worker started against an older database (or with an
// api_server still on the old version) must not run against columns that do not exist yet.
bool SchemaIsCurrent(drogon::orm::DbClientPtr db);

// Applies db/schema.sql unless the database is already current (CurrentSchemaVersion() >=
// kSchemaVersion), in which case it runs no DDL at all and returns at once. Applying takes
// ACCESS EXCLUSIVE locks (every ALTER TABLE does, even "ADD COLUMN IF NOT EXISTS" on an existing
// column), so doing it on every api_server start would queue every jobs statement (worker
// heartbeats, claims, the reaper) behind a worker's long result transaction. When it does apply,
// the transaction sets Postgres' lock_timeout to `lock_timeout` (5 s by default), so a busy
// table makes it fail fast (rethrown error, nothing applied) instead of blocking everyone, and
// kSchemaVersion is recorded in the same transaction.
//
// Splits schema_sql_path's content on ';' and executes each non-empty statement in order.
// A hand-rolled splitter is adequate for this project's own schema.sql (no stored
// procedures, no semicolons inside string literals) -- do not generalize it into a real SQL
// parser. All statements run in ONE transaction (so a failure applies nothing) with
// client_min_messages raised to warning for that transaction only, which silences the
// "relation ... already exists, skipping" NOTICEs every idempotent re-apply would print.
// Returns once the commit is confirmed. Throws std::runtime_error if schema_sql_path can't be
// opened (previously a missing file silently applied nothing, which would let api_server boot
// against an empty database) or the commit fails. A failing statement throws a
// drogon::orm::SqlError carrying the server's SQLSTATE: each statement runs through a temporary
// PL/pgSQL wrapper (pg_temp.pareto_try_exec, dropped again before the commit) that catches the
// error server-side and returns its SQLSTATE, because Drogon's Postgres driver passes on only
// the (localized) message text. Creating that function needs the TEMPORARY privilege on the
// database (PUBLIC has it by default). Without it ApplySchema throws std::runtime_error "...
// schema apply needs the TEMPORARY privilege on the database ..." before running any DDL.
void ApplySchema(drogon::orm::DbClientPtr db, const std::string& schema_sql_path,
                 std::chrono::milliseconds lock_timeout = std::chrono::seconds(5));

// Whether `e` is Postgres' lock_not_available, i.e. ApplySchema gave up waiting for a lock after
// its lock_timeout: true iff `e` is a drogon::orm::SqlError whose sqlState() is "55P03". The
// message text is never read, so the answer is the same in every lc_messages language. Errors
// that did not come through ApplySchema's SQLSTATE wrapper (a plain Failure, a runtime_error)
// are never lock timeouts.
bool IsLockTimeoutError(const std::exception& e);

// api_server's message when ApplySchemaWithRetry gave up: "api_server: failed to apply schema
// from '<path>': <e.what()>", plus a hint that a long-running transaction may be holding the
// tables ONLY when `e` is a lock timeout (IsLockTimeoutError). Any other error (missing file,
// SQL error) is reported as itself.
std::string SchemaApplyFailureMessage(const std::string& schema_path, const std::exception& e);

// ApplySchema with up to `attempts` tries, but ONLY for lock timeouts (IsLockTimeoutError): any
// other error -- a missing schema file, an SQL error -- is rethrown at once, since retrying
// cannot fix it. Between tries it waits first_backoff, then twice that, and so on (each failure
// is written to `log`). When every try timed out it throws a drogon::orm::SqlError (SQLSTATE
// 55P03, so still IsLockTimeoutError) naming how many attempts were made. api_server uses 6
// tries from 1 s.
void ApplySchemaWithRetry(drogon::orm::DbClientPtr db, const std::string& schema_sql_path,
                          int attempts, std::chrono::milliseconds first_backoff,
                          std::ostream& log = std::cerr,
                          std::chrono::milliseconds lock_timeout = std::chrono::seconds(5));

}  // namespace pareto_nbd
