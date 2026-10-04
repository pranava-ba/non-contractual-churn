#pragma once
#include <drogon/orm/DbClient.h>

#include <chrono>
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
// 2: jobs.pit_summary. 3: forecast_results.external_customer_id + the export index.
inline constexpr int kSchemaVersion = 3;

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
