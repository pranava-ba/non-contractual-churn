#include "pareto_nbd/db.hpp"

#include <drogon/orm/Exception.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <future>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace pareto_nbd {

std::string DbConnStringFromEnv() {
    const char* env = std::getenv("PARETO_DB_CONN");
    return (env != nullptr && *env != '\0') ? std::string(env) : kTestConnString;
}

drogon::orm::DbClientPtr ConnectDb(const std::string& conn_str, size_t pool_size) {
    try {
        auto db = drogon::orm::DbClient::newPgClient(conn_str, pool_size == 0 ? 1 : pool_size);
        // newPgClient connects asynchronously; force a real round trip with a short
        // deadline so an unreachable Postgres fails fast instead of hanging.
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        db->execSqlAsync(
            "SELECT 1",
            [promise](const drogon::orm::Result&) { promise->set_value(true); },
            [promise](const drogon::orm::DrogonDbException&) { promise->set_value(false); });
        if (future.wait_for(std::chrono::seconds(2)) != std::future_status::ready ||
            !future.get()) {
            return nullptr;
        }
        return db;
    } catch (...) {
        return nullptr;
    }
}

int CurrentSchemaVersion(drogon::orm::DbClientPtr db) {
    // to_regclass first, so a database without the table is a plain 0, not a failed query. The
    // name is unqualified, like every table in schema.sql, so it resolves through the same
    // search_path the schema was created in and the SELECT below reads.
    auto exists = db->execSqlSync(
        "SELECT to_regclass('schema_version') IS NOT NULL AS present");
    if (!exists[0]["present"].as<bool>()) return 0;
    auto rows = db->execSqlSync("SELECT version FROM schema_version WHERE id = 1");
    return rows.empty() ? 0 : rows[0]["version"].as<int>();
}

SchemaVersions ReadSchemaVersions(drogon::orm::DbClientPtr db) {
    SchemaVersions v;
    auto exists = db->execSqlSync(
        "SELECT to_regclass('schema_version') IS NOT NULL AS present");
    if (!exists[0]["present"].as<bool>()) return v;
    // row_to_json: a database migrated before min_worker_version existed simply has no such key.
    auto rows =
        db->execSqlSync("SELECT row_to_json(s)::text AS j FROM schema_version s WHERE id = 1");
    if (rows.empty()) return v;
    const auto j = nlohmann::json::parse(rows[0]["j"].as<std::string>());
    v.version = j.value("version", 0);
    v.min_worker_version = j.value("min_worker_version", 0);
    return v;
}

bool WorkerSchemaCompatible(const SchemaVersions& versions, int worker_version) {
    return versions.version >= worker_version && worker_version >= versions.min_worker_version;
}

std::string WorkerSchemaIncompatibility(const SchemaVersions& versions, int worker_version) {
    if (versions.version < worker_version) {
        return "schema is out of date (database version " + std::to_string(versions.version) +
               ", this worker needs " + std::to_string(worker_version) +
               "): start the new api_server first";
    }
    if (worker_version < versions.min_worker_version) {
        return "this worker is too old for the database (worker schema version " +
               std::to_string(worker_version) + ", the database requires at least " +
               std::to_string(versions.min_worker_version) +
               "): not claiming jobs, upgrade the worker";
    }
    return "";
}

ExportKeyBackfillProgress BackfillExportKeys(drogon::orm::DbClientPtr db,
                                             ExportKeyBackfillCursor& cursor, int batch_rows,
                                             int max_batches, std::chrono::milliseconds pause,
                                             const std::atomic<bool>* stop, std::ostream* log) {
    ExportKeyBackfillProgress progress;
    while (max_batches <= 0 || progress.batches < max_batches) {
        if (stop != nullptr && stop->load()) break;
        // One short statement: the next batch_rows keys of the unique (job_id, customer_id)
        // index after the cursor, and the NULL rows among them filled from customers.
        auto r = db->execSqlSync(
            "WITH batch AS ("
            " SELECT job_id, customer_id FROM forecast_results"
            " WHERE (job_id, customer_id) > ($1::uuid, $2::uuid)"
            " ORDER BY job_id, customer_id LIMIT $3::int),"
            " upd AS ("
            " UPDATE forecast_results fr SET external_customer_id = c.external_customer_id"
            " FROM batch b, customers c"
            " WHERE fr.job_id = b.job_id AND fr.customer_id = b.customer_id"
            " AND c.id = fr.customer_id AND fr.external_customer_id IS NULL"
            " RETURNING 1),"
            " last AS (SELECT job_id, customer_id FROM batch"
            " ORDER BY job_id DESC, customer_id DESC LIMIT 1) "
            "SELECT (SELECT count(*) FROM batch) AS scanned, (SELECT count(*) FROM upd) AS updated,"
            " (SELECT job_id::text FROM last) AS last_job,"
            " (SELECT customer_id::text FROM last) AS last_customer",
            cursor.job_id, cursor.customer_id, batch_rows);
        const int64_t scanned = r[0]["scanned"].as<int64_t>();
        progress.rows_scanned += scanned;
        progress.rows_updated += r[0]["updated"].as<int64_t>();
        ++progress.batches;
        if (scanned > 0) {
            cursor.job_id = r[0]["last_job"].as<std::string>();
            cursor.customer_id = r[0]["last_customer"].as<std::string>();
        }
        if (scanned < batch_rows) {
            progress.complete = true;
            break;
        }
        if (log != nullptr && progress.batches % 100 == 0) {
            *log << "export key backfill: " << progress.rows_scanned << " rows scanned, "
                 << progress.rows_updated << " filled so far\n" << std::flush;
        }
        if (pause.count() > 0) std::this_thread::sleep_for(pause);
    }
    return progress;
}

void RunExportKeyBackfill(drogon::orm::DbClientPtr db, const std::atomic<bool>& stop,
                          std::ostream& log) {
    ExportKeyBackfillCursor cursor;
    while (!stop.load()) {
        try {
            auto pending = db->execSqlSync(
                "SELECT EXISTS (SELECT 1 FROM forecast_results "
                "WHERE external_customer_id IS NULL) AS pending");
            if (!pending[0]["pending"].as<bool>()) return;
            log << "export key backfill: filling forecast_results.external_customer_id for rows "
                   "written before schema version 3 (in the background)\n"
                << std::flush;
            const auto p = BackfillExportKeys(db, cursor, 5000, 0, std::chrono::milliseconds(50),
                                              &stop, &log);
            if (p.complete) {
                log << "export key backfill: done (" << p.rows_updated << " rows filled)\n"
                    << std::flush;
                return;
            }
        } catch (const std::exception& e) {
            try {
                log << "export key backfill: " << e.what() << " (retrying in 30 s)\n"
                    << std::flush;
            } catch (...) {
            }
            for (int i = 0; i < 300 && !stop.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }
}

namespace {

// Drogon 1.9's Postgres driver turns every server error into a plain drogon::orm::Failure that
// carries only PQerrorMessage() -- localized text, no SQLSTATE. So ApplySchema runs each schema
// statement through this server-side wrapper instead: the PL/pgSQL exception block catches the
// error and hands its SQLSTATE (and message) back as an ordinary result row. The block runs as a
// subtransaction, so a failed statement leaves nothing behind, and the caller then aborts the
// whole transaction. (WHEN OTHERS does not catch query_canceled, e.g. a statement_timeout, which
// still reaches the client as a plain Failure and is not retried.)
constexpr const char* kCreateTryExec =
    "CREATE OR REPLACE FUNCTION pg_temp.pareto_try_exec(stmt text, "
    "OUT err_state text, OUT err_message text) LANGUAGE plpgsql AS $pareto_try_exec$ "
    "BEGIN EXECUTE stmt; "
    "EXCEPTION WHEN OTHERS THEN err_state := SQLSTATE; err_message := SQLERRM; "
    "END $pareto_try_exec$";

// Runs `stmt` in `trans` via pg_temp.pareto_try_exec; on a server error throws a
// drogon::orm::SqlError whose sqlState() is the server's SQLSTATE.
void ExecWithSqlState(const std::shared_ptr<drogon::orm::Transaction>& trans,
                      const std::string& stmt) {
    auto r = trans->execSqlSync(
        "SELECT err_state, err_message FROM pg_temp.pareto_try_exec($1)", stmt);
    if (r[0]["err_state"].isNull()) return;
    const std::string state = r[0]["err_state"].as<std::string>();
    throw drogon::orm::SqlError("ApplySchema: statement failed (SQLSTATE " + state + "): " +
                                    r[0]["err_message"].as<std::string>(),
                                stmt, state.c_str());
}

}  // namespace

bool IsLockTimeoutError(const std::exception& e) {
    // The SQLSTATE only, never the message: that is in the server's lc_messages language.
    const auto* sql = dynamic_cast<const drogon::orm::SqlError*>(&e);
    return sql != nullptr && sql->sqlState() == "55P03";
}

std::string SchemaApplyFailureMessage(const std::string& schema_path, const std::exception& e) {
    std::string msg =
        "api_server: failed to apply schema from '" + schema_path + "': " + e.what();
    if (IsLockTimeoutError(e)) {
        msg += " -- a long-running transaction may be holding the tables (e.g. a worker writing "
               "a large job); retry when it has finished, or stop the workers for the upgrade";
    }
    return msg;
}

bool SchemaIsCurrent(drogon::orm::DbClientPtr db) {
    return CurrentSchemaVersion(db) >= kSchemaVersion;
}

void ApplySchemaWithRetry(drogon::orm::DbClientPtr db, const std::string& schema_sql_path,
                          int attempts, std::chrono::milliseconds first_backoff,
                          std::ostream& log, std::chrono::milliseconds lock_timeout) {
    std::chrono::milliseconds wait = first_backoff;
    for (int attempt = 1;; ++attempt) {
        try {
            ApplySchema(db, schema_sql_path, lock_timeout);
            return;
        } catch (const std::exception& e) {
            if (!IsLockTimeoutError(e)) throw;  // a missing file or SQL error: retrying won't help
            if (attempt >= attempts) {
                // Still a SqlError carrying 55P03, so callers (SchemaApplyFailureMessage) can
                // tell it was a lock timeout without reading the text.
                const auto& sql = dynamic_cast<const drogon::orm::SqlError&>(e);
                throw drogon::orm::SqlError("schema could not be applied after " +
                                                std::to_string(attempt) +
                                                " attempt(s): " + e.what(),
                                            sql.query(), sql.sqlState().c_str());
            }
            log << "schema apply attempt " << attempt << " of " << attempts
                << " failed (retrying in " << wait.count() << " ms): " << e.what() << "\n";
            std::this_thread::sleep_for(wait);
            wait *= 2;
        }
    }
}

void ApplySchema(drogon::orm::DbClientPtr db, const std::string& schema_sql_path,
                 std::chrono::milliseconds lock_timeout) {
    // Already current: no DDL, no ACCESS EXCLUSIVE lock, nothing to wait for.
    if (CurrentSchemaVersion(db) >= kSchemaVersion) return;

    std::ifstream f(schema_sql_path);
    if (!f) {
        throw std::runtime_error("ApplySchema: cannot open schema file '" + schema_sql_path + "'");
    }
    std::stringstream buf;
    buf << f.rdbuf();
    std::string sql = buf.str();

    // One transaction: SET LOCAL only lasts for it, and it pins every statement to the same
    // pooled connection (a plain session SET would only affect whichever connection ran it).
    auto trans = db->newTransaction();
    auto committed = std::make_shared<std::promise<bool>>();
    auto commit_result = committed->get_future();
    trans->setCommitCallback([committed](bool ok) { committed->set_value(ok); });
    try {
        trans->execSqlSync("SET LOCAL client_min_messages TO warning");
        // Fail fast on a busy table instead of queueing every later jobs statement behind us.
        trans->execSqlSync("SET LOCAL lock_timeout = '" +
                           std::to_string((std::max)(lock_timeout.count(), int64_t{1})) + "ms'");
        // Every statement below goes through it, so a lock timeout arrives as SQLSTATE 55P03.
        // Creating it needs TEMPORARY on the database (PUBLIC has it by default): checked first
        // so a hardened database gets an actionable message, not a localized generic one.
        auto temp_ok = trans->execSqlSync(
            "SELECT has_database_privilege(current_database(), 'TEMPORARY') AS ok, "
            "current_database() AS db, current_user AS usr");
        if (!temp_ok[0]["ok"].as<bool>()) {
            throw std::runtime_error(
                "ApplySchema: schema apply needs the TEMPORARY privilege on the database '" +
                temp_ok[0]["db"].as<std::string>() + "' (GRANT TEMPORARY ON DATABASE " +
                temp_ok[0]["db"].as<std::string>() + " TO " + temp_ok[0]["usr"].as<std::string>() +
                ")");
        }
        trans->execSqlSync(kCreateTryExec);
        size_t start = 0;
        while (start < sql.size()) {
            size_t end = sql.find(';', start);
            if (end == std::string::npos) break;
            std::string stmt = sql.substr(start, end - start);
            // skip whitespace-only/comment-only fragments between real statements
            if (stmt.find_first_not_of(" \t\r\n") != std::string::npos) {
                ExecWithSqlState(trans, stmt);
            }
            start = end + 1;
        }
        // Recorded in the same transaction: the version exists exactly when the schema does.
        // GREATEST keeps a newer version a newer api_server already recorded.
        ExecWithSqlState(trans,
                         "INSERT INTO schema_version (id, version, min_worker_version) VALUES (1, " +
                             std::to_string(kSchemaVersion) + ", " +
                             std::to_string(kMinWorkerSchemaVersion) +
                             ") ON CONFLICT (id) DO UPDATE SET version = "
                             "GREATEST(schema_version.version, EXCLUDED.version), "
                             "min_worker_version = GREATEST(schema_version.min_worker_version, "
                             "EXCLUDED.min_worker_version)");
        // Leave nothing behind on the pooled connection.
        trans->execSqlSync("DROP FUNCTION pg_temp.pareto_try_exec(text)");
    } catch (...) {
        trans->rollback();
        throw;
    }
    trans.reset();  // the last reference: Drogon sends COMMIT now
    if (commit_result.wait_for(std::chrono::seconds(60)) != std::future_status::ready ||
        !commit_result.get()) {
        throw std::runtime_error("ApplySchema: could not commit the schema from '" +
                                 schema_sql_path + "'");
    }
}

}  // namespace pareto_nbd
