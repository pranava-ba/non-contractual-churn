#include "pareto_nbd/db.hpp"

#include <chrono>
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

void ApplySchema(drogon::orm::DbClientPtr db, const std::string& schema_sql_path) {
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
