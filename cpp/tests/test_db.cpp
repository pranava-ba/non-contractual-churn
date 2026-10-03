#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

#include "pareto_nbd/db.hpp"
#include "scoped_env.hpp"

TEST_CASE("ConnectDb connects and ApplySchema seeds the default business", "[db]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable at " + pareto_nbd::kTestConnString); }

    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");

    auto result = db->execSqlSync(
        "SELECT name FROM businesses WHERE id = $1::uuid", pareto_nbd::kDefaultBusinessId);
    REQUIRE(result.size() == 1);
    REQUIRE(result[0]["name"].as<std::string>() == "default");
}

TEST_CASE("DbConnStringFromEnv defaults to the dev DSN and follows PARETO_DB_CONN", "[db][i7]") {
    {
        pareto_nbd::test::ScopedEnv env("PARETO_DB_CONN", std::nullopt);
        REQUIRE(pareto_nbd::DbConnStringFromEnv() == pareto_nbd::kTestConnString);
    }
    {
        const std::string dsn = "host=db.internal port=6543 dbname=x user=y password=z";
        pareto_nbd::test::ScopedEnv env("PARETO_DB_CONN", dsn);
        REQUIRE(pareto_nbd::DbConnStringFromEnv() == dsn);
    }
}

// ---------------------------------------------------------------------------------------------
// Final-review fix: ApplySchema runs no DDL when the schema is current, fails fast on a busy
// table when it does apply, and the worker can check the version before it starts.
// ---------------------------------------------------------------------------------------------

namespace {

const std::string kSchemaPath = std::string(PROJECT_ROOT_DIR) + "/db/schema.sql";

void SetRecordedVersion(const drogon::orm::DbClientPtr& db, int version) {
    db->execSqlSync("UPDATE schema_version SET version = $1 WHERE id = 1", version);
}

// Holds a lock on `jobs` that conflicts with ALTER TABLE (ROW EXCLUSIVE, what any INSERT or
// UPDATE on jobs takes, e.g. a worker's long result transaction) on its own connection until
// Release() or destruction. On exit it also puts the recorded version back to current, so a
// failing REQUIRE never leaves the shared dev database looking out of date.
class JobsLockHolder {
public:
    explicit JobsLockHolder(drogon::orm::DbClientPtr main_db)
        : main_db_(std::move(main_db)),
          holder_db_(pareto_nbd::ConnectDb(pareto_nbd::kTestConnString)) {
        REQUIRE(holder_db_);
        trans_ = holder_db_->newTransaction();
        trans_->execSqlSync("LOCK TABLE jobs IN ROW EXCLUSIVE MODE");
    }
    void Release() {
        if (trans_) {
            trans_->rollback();
            trans_.reset();
        }
    }
    ~JobsLockHolder() {
        Release();
        try {
            pareto_nbd::ApplySchema(main_db_, kSchemaPath);
        } catch (...) {
        }
    }

private:
    drogon::orm::DbClientPtr main_db_;
    drogon::orm::DbClientPtr holder_db_;
    std::shared_ptr<drogon::orm::Transaction> trans_;
};

// FNV-1a over the file with CRs removed (the checkout may use CRLF or LF).
uint64_t SchemaFileHash() {
    std::ifstream f(kSchemaPath, std::ios::binary);
    REQUIRE(f);
    std::stringstream buf;
    buf << f.rdbuf();
    uint64_t h = 1469598103934665603ULL;
    for (char c : buf.str()) {
        if (c == '\r') continue;
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

}  // namespace

TEST_CASE("db/schema.sql is pinned to kSchemaVersion", "[db][schema]") {
    // When this fails you changed db/schema.sql: bump kSchemaVersion in db.hpp (so existing
    // databases get the change applied) and then update both numbers below.
    constexpr int kPinnedVersion = 2;
    constexpr uint64_t kPinnedHash = 9325789698366223471ULL;
    INFO("schema.sql FNV-1a (CR-stripped): " << SchemaFileHash() << "ULL");
    REQUIRE(pareto_nbd::kSchemaVersion == kPinnedVersion);
    REQUIRE(SchemaFileHash() == kPinnedHash);
}

TEST_CASE("ApplySchema records the version and skips all DDL when the schema is current",
          "[db][schema]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
    REQUIRE(pareto_nbd::SchemaIsCurrent(db));

    // A conflicting lock on jobs is held (as a worker writing results would): a current schema
    // must not even try an ALTER, so ApplySchema returns at once instead of waiting.
    JobsLockHolder lock(db);
    auto done = std::async(std::launch::async, [&] { pareto_nbd::ApplySchema(db, kSchemaPath); });
    const bool returned = done.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    lock.Release();  // lets a (wrongly) blocked ApplySchema finish before `done` is destroyed
    REQUIRE(returned);
    done.get();
}

TEST_CASE("ApplySchema applies an out-of-date schema and records the current version",
          "[db][schema]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);

    SetRecordedVersion(db, 0);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == 0);
    REQUIRE_FALSE(pareto_nbd::SchemaIsCurrent(db));
    pareto_nbd::ApplySchema(db, kSchemaPath);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
    REQUIRE(pareto_nbd::SchemaIsCurrent(db));

    // A newer version (recorded by a newer api_server) is left alone, and counts as current.
    SetRecordedVersion(db, pareto_nbd::kSchemaVersion + 5);
    pareto_nbd::ApplySchema(db, kSchemaPath);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion + 5);
    REQUIRE(pareto_nbd::SchemaIsCurrent(db));
    SetRecordedVersion(db, pareto_nbd::kSchemaVersion);
}

TEST_CASE("ApplySchema on a busy jobs table gives up after its lock timeout", "[db][schema]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    SetRecordedVersion(db, 0);

    JobsLockHolder lock(db);  // also restores the version when the test ends
    const auto t0 = std::chrono::steady_clock::now();
    auto attempt = std::async(std::launch::async, [&] {
        pareto_nbd::ApplySchema(db, kSchemaPath, std::chrono::milliseconds(500));
    });
    const bool finished = attempt.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    if (!finished) lock.Release();  // let a hung apply finish before `attempt` is destroyed
    REQUIRE(finished);
    REQUIRE_THROWS(attempt.get());
    REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
    // Nothing was applied: the version is still the old one.
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == 0);

    // The retry helper makes a bounded number of attempts, logs each failure and says so.
    std::ostringstream log;
    try {
        pareto_nbd::ApplySchemaWithRetry(db, kSchemaPath, 2, std::chrono::milliseconds(50), log,
                                         std::chrono::milliseconds(300));
        FAIL("ApplySchemaWithRetry did not throw");
    } catch (const std::runtime_error& e) {
        REQUIRE(std::string(e.what()).find("after 2 attempt(s)") != std::string::npos);
    }
    REQUIRE(log.str().find("attempt 1 of 2 failed") != std::string::npos);

    // Once the lock is gone, the retry helper succeeds.
    lock.Release();
    pareto_nbd::ApplySchemaWithRetry(db, kSchemaPath, 2, std::chrono::milliseconds(50), log);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
}

TEST_CASE("ApplySchemaWithRetry fails fast on errors a retry cannot fix", "[db][schema]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    struct RestoreVersion {
        drogon::orm::DbClientPtr db;
        ~RestoreVersion() {
            try {
                pareto_nbd::ApplySchema(db, kSchemaPath);
            } catch (...) {
            }
        }
    } restore{db};
    SetRecordedVersion(db, 0);  // so ApplySchema really reads and runs the file

    // A missing schema file: rethrown at once, not retried for ~31 s.
    {
        std::ostringstream log;
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE_THROWS(pareto_nbd::ApplySchemaWithRetry(
            db, kSchemaPath + ".does-not-exist", 6, std::chrono::seconds(1), log));
        REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        REQUIRE(log.str().empty());
    }
    // Invalid SQL: the same.
    {
        const std::string bad =
            (std::filesystem::temp_directory_path() / "pareto_test_6b_bad_schema.sql").string();
        { std::ofstream(bad) << "SELECT * FROM pareto_no_such_table_6b;\n"; }
        std::ostringstream log;
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE_THROWS(
            pareto_nbd::ApplySchemaWithRetry(db, bad, 6, std::chrono::seconds(1), log));
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        std::remove(bad.c_str());
        REQUIRE(elapsed < std::chrono::seconds(2));
        REQUIRE(log.str().empty());
    }
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == 0);  // nothing was applied
}

TEST_CASE("IsLockTimeoutError recognises only lock timeouts", "[db][schema]") {
    REQUIRE(pareto_nbd::IsLockTimeoutError(
        std::runtime_error("ERROR:  canceling statement due to lock timeout")));
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(
        std::runtime_error("ERROR:  relation \"x\" does not exist")));
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(
        std::runtime_error("ApplySchema: cannot open schema file 'x'")));
}

TEST_CASE("SchemaApplyFailureMessage hints at a long transaction only for lock timeouts",
          "[db][schema]") {
    const std::string hint = "a long-running transaction may be holding the tables";
    // What ApplySchemaWithRetry throws when every attempt timed out.
    const std::string lock = pareto_nbd::SchemaApplyFailureMessage(
        "db/schema.sql",
        std::runtime_error("schema could not be applied after 6 attempt(s): ERROR:  canceling "
                           "statement due to lock timeout"));
    REQUIRE(lock.rfind("api_server: failed to apply schema from 'db/schema.sql': schema could "
                       "not be applied after 6 attempt(s)", 0) == 0);
    REQUIRE(lock.find(hint) != std::string::npos);

    for (const char* other : {"ApplySchema: cannot open schema file 'db/schema.sql'",
                              "ERROR:  relation \"x\" does not exist"}) {
        INFO(other);
        const std::string m =
            pareto_nbd::SchemaApplyFailureMessage("db/schema.sql", std::runtime_error(other));
        REQUIRE(m == std::string("api_server: failed to apply schema from 'db/schema.sql': ") +
                         other);
        REQUIRE(m.find(hint) == std::string::npos);
    }
}

// The table is created unqualified by schema.sql, so it lives in the first schema of the
// connection's search_path; CurrentSchemaVersion must look it up the same way.
TEST_CASE("CurrentSchemaVersion follows the connection's search_path", "[db][schema]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);  // public.schema_version exists
    db->execSqlSync("DROP SCHEMA IF EXISTS pareto_sp_test_6b CASCADE");
    db->execSqlSync("CREATE SCHEMA pareto_sp_test_6b");
    struct DropOnExit {
        drogon::orm::DbClientPtr db;
        ~DropOnExit() {
            try {
                db->execSqlSync("DROP SCHEMA IF EXISTS pareto_sp_test_6b CASCADE");
            } catch (...) {
            }
        }
    } drop{db};

    auto scoped = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString +
                                        " options='-c search_path=pareto_sp_test_6b'");
    REQUIRE(scoped);
    // No schema_version in that search_path: 0, not an error (and not public's row).
    REQUIRE(pareto_nbd::CurrentSchemaVersion(scoped) == 0);
    scoped->execSqlSync(
        "CREATE TABLE schema_version (id INTEGER PRIMARY KEY, version INTEGER NOT NULL)");
    scoped->execSqlSync("INSERT INTO schema_version VALUES (1, 42)");
    REQUIRE(pareto_nbd::CurrentSchemaVersion(scoped) == 42);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
}
