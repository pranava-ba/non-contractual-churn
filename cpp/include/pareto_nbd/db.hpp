#pragma once
#include <drogon/orm/DbClient.h>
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

// Splits schema_sql_path's content on ';' and executes each non-empty statement in order.
// A hand-rolled splitter is adequate for this project's own schema.sql (no stored
// procedures, no semicolons inside string literals) -- do not generalize it into a real SQL
// parser. All statements run in ONE transaction (so a failure applies nothing) with
// client_min_messages raised to warning for that transaction only, which silences the
// "relation ... already exists, skipping" NOTICEs every idempotent re-apply would print.
// Returns once the commit is confirmed. Throws std::runtime_error if schema_sql_path can't be
// opened (previously a missing file silently applied nothing, which would let api_server boot
// against an empty database) or the commit fails, and rethrows a failing statement's error.
void ApplySchema(drogon::orm::DbClientPtr db, const std::string& schema_sql_path);

}  // namespace pareto_nbd
