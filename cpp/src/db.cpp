#include "pareto_nbd/db.hpp"

#include <drogon/orm/Exception.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <future>
#include <sstream>
#include <stdexcept>
#include <string_view>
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

bool IsLockTimeoutError(const std::exception& e) {
    if (const auto* sql = dynamic_cast<const drogon::orm::SqlError*>(&e)) {
        if (sql->sqlState() == "55P03") return true;
    }
    const std::string_view msg = e.what();
    return msg.find("lock timeout") != std::string_view::npos ||
           msg.find("55P03") != std::string_view::npos;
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
                throw std::runtime_error("schema could not be applied after " +
                                         std::to_string(attempt) + " attempt(s): " + e.what());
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
        size_t start = 0;
        while (start < sql.size()) {
            size_t end = sql.find(';', start);
            if (end == std::string::npos) break;
            std::string stmt = sql.substr(start, end - start);
            // skip whitespace-only/comment-only fragments between real statements
            if (stmt.find_first_not_of(" \t\r\n") != std::string::npos) {
                trans->execSqlSync(stmt);
            }
            start = end + 1;
        }
        // Recorded in the same transaction: the version exists exactly when the schema does.
        // GREATEST keeps a newer version a newer api_server already recorded.
        trans->execSqlSync(
            "INSERT INTO schema_version (id, version) VALUES (1, $1) "
            "ON CONFLICT (id) DO UPDATE SET version = GREATEST(schema_version.version, "
            "EXCLUDED.version)",
            kSchemaVersion);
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
