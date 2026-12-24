#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>

#include <drogon/orm/Exception.h>

#include "pareto_nbd/db.hpp"
#include "job_cleanup.hpp"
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

// kTestConnString with some key=value settings replaced (or added): a DSN for a throwaway
// database or role on the same server, so the host and port always follow the dev DSN.
std::string TestDsnWith(const std::vector<std::pair<std::string, std::string>>& overrides) {
    std::istringstream in(pareto_nbd::kTestConnString);
    std::vector<std::pair<std::string, std::string>> parts;
    std::string token;
    while (in >> token) {
        const auto eq = token.find('=');
        parts.emplace_back(token.substr(0, eq), eq == std::string::npos ? "" : token.substr(eq + 1));
    }
    for (const auto& [key, value] : overrides) {
        auto it = std::find_if(parts.begin(), parts.end(),
                               [&](const auto& p) { return p.first == key; });
        if (it != parts.end()) {
            it->second = value;
        } else {
            parts.emplace_back(key, value);
        }
    }
    std::string out;
    for (const auto& [key, value] : parts) {
        if (!out.empty()) out += ' ';
        out += key + "=" + value;
    }
    return out;
}

// Holds a lock on `jobs` that conflicts with ALTER TABLE (ROW EXCLUSIVE, what any INSERT or
// UPDATE on jobs takes, e.g. a worker's long result transaction) on its own connection until
// Release() or destruction. On exit it also puts the recorded version back to current, so a
// failing REQUIRE never leaves the shared dev database looking out of date.
// `conn_str` must reach the same database as `main_db`.
class JobsLockHolder {
public:
    explicit JobsLockHolder(drogon::orm::DbClientPtr main_db,
                            const std::string& conn_str = pareto_nbd::kTestConnString)
        : main_db_(std::move(main_db)),
          holder_db_(pareto_nbd::ConnectDb(conn_str)) {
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
    constexpr int kPinnedVersion = 7;
    constexpr uint64_t kPinnedHash = 17307837807978789543ULL;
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

// The decision reads only the SQLSTATE a SqlError carries, never the message text, so it is the
// same whatever language the server writes its messages in.
TEST_CASE("IsLockTimeoutError reads SQLSTATE 55P03 and ignores the message text",
          "[db][schema]") {
    using drogon::orm::SqlError;
    REQUIRE(pareto_nbd::IsLockTimeoutError(SqlError("unrelated words", "", "55P03")));
    REQUIRE(pareto_nbd::IsLockTimeoutError(
        SqlError("FEHLER:  storniere Anfrage wegen Zeitueberschreitung einer Sperre", "ALTER",
                 "55P03")));
    // An English lock-timeout message without the code is NOT a lock timeout...
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(
        std::runtime_error("ERROR:  canceling statement due to lock timeout")));
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(
        drogon::orm::Failure("ERROR:  canceling statement due to lock timeout (55P03)")));
    // ...nor is any other SQLSTATE, whatever its message says.
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(
        SqlError("canceling statement due to lock timeout", "", "42P01")));
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(SqlError("x", "", "")));
    REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(
        std::runtime_error("ApplySchema: cannot open schema file 'x'")));
}

TEST_CASE("SchemaApplyFailureMessage hints at a long transaction only for lock timeouts",
          "[db][schema]") {
    const std::string hint = "a long-running transaction may be holding the tables";
    // What ApplySchemaWithRetry throws when every attempt timed out: the message is whatever the
    // server said (here German), the SQLSTATE is what counts.
    const std::string lock = pareto_nbd::SchemaApplyFailureMessage(
        "db/schema.sql",
        drogon::orm::SqlError("schema could not be applied after 6 attempt(s): storniere Anfrage "
                              "wegen Zeitueberschreitung einer Sperre",
                              "", "55P03"));
    REQUIRE(lock.rfind("api_server: failed to apply schema from 'db/schema.sql': schema could "
                       "not be applied after 6 attempt(s)", 0) == 0);
    REQUIRE(lock.find(hint) != std::string::npos);

    for (const char* other : {"ApplySchema: cannot open schema file 'db/schema.sql'",
                              "ERROR:  relation \"x\" does not exist",
                              "ERROR:  canceling statement due to lock timeout"}) {
        INFO(other);
        const std::string m =
            pareto_nbd::SchemaApplyFailureMessage("db/schema.sql", std::runtime_error(other));
        REQUIRE(m == std::string("api_server: failed to apply schema from 'db/schema.sql': ") +
                         other);
        REQUIRE(m.find(hint) == std::string::npos);
    }
}

// ApplySchema runs every statement through a pg_temp function, so a role without the TEMPORARY
// privilege must get an explicit, actionable error (decided from has_database_privilege, not
// from a localized server message), and nothing is retried. Runs in a throwaway database on the
// dev server (revoking TEMP from PUBLIC there touches nothing else) with a throwaway role.
TEST_CASE("ApplySchema names the missing TEMPORARY privilege", "[db][schema]") {
    auto admin = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!admin) { SKIP("Postgres not reachable"); }
    const std::string kDb = "pareto_notemp_test";
    const std::string kRole = "pareto_notemp_test";
    auto cleanup = [&] {
        admin->execSqlSync("DROP DATABASE IF EXISTS " + kDb + " WITH (FORCE)");
        admin->execSqlSync("DROP ROLE IF EXISTS " + kRole);
    };
    cleanup();  // leftovers of an aborted earlier run
    struct Cleanup {
        std::function<void()> fn;
        ~Cleanup() {
            try {
                fn();
            } catch (...) {
            }
        }
    } on_exit{cleanup};
    admin->execSqlSync("CREATE ROLE " + kRole + " LOGIN PASSWORD 'notemp'");
    admin->execSqlSync("CREATE DATABASE " + kDb);
    admin->execSqlSync("REVOKE TEMPORARY ON DATABASE " + kDb + " FROM PUBLIC");

    // Same host and port as the dev DSN (kTestConnString), only the database and role differ.
    auto notemp = pareto_nbd::ConnectDb(
        TestDsnWith({{"dbname", kDb}, {"user", kRole}, {"password", "notemp"}}));
    REQUIRE(notemp);
    std::ostringstream log;
    std::string what;
    try {
        pareto_nbd::ApplySchemaWithRetry(notemp, kSchemaPath, 6, std::chrono::seconds(1), log);
    } catch (const std::exception& e) {
        what = e.what();
        REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(e));
    }
    INFO(what);
    REQUIRE(what.find("schema apply needs the TEMPORARY privilege on the database") !=
            std::string::npos);
    REQUIRE(log.str().empty());  // not retried
    REQUIRE(pareto_nbd::CurrentSchemaVersion(notemp) == 0);  // nothing was applied
    notemp.reset();
}

// ---------------------------------------------------------------------------------------------
// Ops hardening 2, Task 1: lock-timeout detection on a server whose messages are NOT English.
// The dev Postgres (alpine) is built without NLS and always answers in English, so these tests
// use the compose service postgres-i18n (Debian postgres:16, lc_messages=de_DE.UTF-8) on
// 127.0.0.1:5433, or PARETO_TEST_I18N_DB_CONN when set.
// ---------------------------------------------------------------------------------------------

namespace {

std::string I18nConnString() {
    const char* env = std::getenv("PARETO_TEST_I18N_DB_CONN");
    return (env != nullptr && *env != '\0')
               ? std::string(env)
               : "host=127.0.0.1 port=5433 dbname=pareto_nbd user=pareto_nbd "
                 "password=pareto_nbd_dev";
}

// A client on the non-English server with the schema applied, or nullptr with `why_not` set to
// why the test cannot run (it then SKIPs with that message).
drogon::orm::DbClientPtr ConnectNonEnglishDb(std::string& why_not) {
    auto db = pareto_nbd::ConnectDb(I18nConnString());
    if (!db) {
        why_not = "non-English Postgres not reachable at '" + I18nConnString() +
                  "' -- start it with `docker compose --profile i18n up -d postgres-i18n`";
        return nullptr;
    }
    const auto lc = db->execSqlSync("SHOW lc_messages")[0][0].as<std::string>();
    std::string probe;
    try {
        db->execSqlSync("SELECT * FROM pareto_i18n_probe_no_such_table");
    } catch (const std::exception& e) {
        probe = e.what();
    }
    // English text means the server has no translations (or an English locale): useless here.
    // This text match is TEST-ONLY: it decides whether the test can run, never what the code
    // under test does (IsLockTimeoutError reads only the SQLSTATE).
    if (probe.empty() || probe.find("does not exist") != std::string::npos) {
        why_not = "Postgres at '" + I18nConnString() + "' (lc_messages=" + lc +
                  ") does not write non-English messages: '" + probe + "'";
        return nullptr;
    }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    return db;
}

}  // namespace

TEST_CASE("Non-English server: a lock timeout is still recognised and retried",
          "[db][schema][i18n]") {
    std::string why_not;
    auto db = ConnectNonEnglishDb(why_not);
    if (!db) { SKIP(why_not); }
    SetRecordedVersion(db, 0);

    JobsLockHolder lock(db, I18nConnString());  // also restores the version when the test ends
    std::ostringstream log;
    try {
        pareto_nbd::ApplySchemaWithRetry(db, kSchemaPath, 2, std::chrono::milliseconds(50), log,
                                         std::chrono::milliseconds(300));
        FAIL("ApplySchemaWithRetry did not throw");
    } catch (const std::exception& e) {
        INFO(e.what());
        REQUIRE(pareto_nbd::IsLockTimeoutError(e));
        REQUIRE(std::string(e.what()).find("after 2 attempt(s)") != std::string::npos);
        // The hint is given, from the code alone.
        REQUIRE(pareto_nbd::SchemaApplyFailureMessage("s.sql", e).find("long-running") !=
                std::string::npos);
    }
    INFO(log.str());
    REQUIRE(log.str().find("attempt 1 of 2 failed") != std::string::npos);
    // The server really answered in its own language: no English text was there to match.
    REQUIRE(log.str().find("lock timeout") == std::string::npos);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == 0);  // nothing was applied

    lock.Release();
    pareto_nbd::ApplySchemaWithRetry(db, kSchemaPath, 2, std::chrono::milliseconds(50), log);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
}

TEST_CASE("Non-English server: other failures fail fast and are not retried",
          "[db][schema][i18n]") {
    std::string why_not;
    auto db = ConnectNonEnglishDb(why_not);
    if (!db) { SKIP(why_not); }
    struct RestoreVersion {
        drogon::orm::DbClientPtr db;
        ~RestoreVersion() {
            try {
                pareto_nbd::ApplySchema(db, kSchemaPath);
            } catch (...) {
            }
        }
    } restore{db};
    SetRecordedVersion(db, 0);

    // A missing schema file.
    {
        std::ostringstream log;
        const auto t0 = std::chrono::steady_clock::now();
        try {
            pareto_nbd::ApplySchemaWithRetry(db, kSchemaPath + ".does-not-exist", 6,
                                             std::chrono::seconds(1), log);
            FAIL("ApplySchemaWithRetry did not throw");
        } catch (const std::exception& e) {
            REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(e));
        }
        REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        REQUIRE(log.str().empty());
    }
    // Invalid SQL, reported by the server in German.
    {
        const std::string bad =
            (std::filesystem::temp_directory_path() / "pareto_test_i18n_bad_schema.sql").string();
        { std::ofstream(bad) << "SELECT * FROM pareto_no_such_table_i18n;\n"; }
        std::ostringstream log;
        std::string what;
        const auto t0 = std::chrono::steady_clock::now();
        try {
            pareto_nbd::ApplySchemaWithRetry(db, bad, 6, std::chrono::seconds(1), log);
        } catch (const std::exception& e) {
            what = e.what();
            REQUIRE_FALSE(pareto_nbd::IsLockTimeoutError(e));
        }
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        std::remove(bad.c_str());
        INFO(what);
        REQUIRE_FALSE(what.empty());
        REQUIRE(what.find("does not exist") == std::string::npos);  // German, not English
        REQUIRE(elapsed < std::chrono::seconds(2));
        REQUIRE(log.str().empty());
    }
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == 0);  // nothing was applied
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
    // A schema_version table from before min_worker_version existed reads as minimum 0.
    const auto versions = pareto_nbd::ReadSchemaVersions(scoped);
    REQUIRE(versions.version == 42);
    REQUIRE(versions.min_worker_version == 0);
}

// ---------------------------------------------------------------------------------------------
// Ops hardening 2, Task 2 fixes: mixed-version safety and a metadata-only v3 migration.
// ---------------------------------------------------------------------------------------------

TEST_CASE("WorkerSchemaCompatible: database at least as new, and not requiring a newer worker",
          "[db][schema][compat]") {
    using pareto_nbd::SchemaVersions;
    using pareto_nbd::WorkerSchemaCompatible;
    // A new worker against an old database: refused.
    REQUIRE_FALSE(WorkerSchemaCompatible(SchemaVersions{2, 0}, 3));
    REQUIRE(pareto_nbd::WorkerSchemaIncompatibility(SchemaVersions{2, 0}, 3).find("out of date") !=
            std::string::npos);
    // An old worker against a database whose api_server raised the minimum above it: refused.
    REQUIRE_FALSE(WorkerSchemaCompatible(SchemaVersions{3, 3}, 2));
    REQUIRE_FALSE(WorkerSchemaCompatible(SchemaVersions{4, 4}, 3));
    REQUIRE(pareto_nbd::WorkerSchemaIncompatibility(SchemaVersions{4, 4}, 3).find("too old") !=
            std::string::npos);
    // Equal: fine.
    REQUIRE(WorkerSchemaCompatible(SchemaVersions{3, 3}, 3));
    REQUIRE(pareto_nbd::WorkerSchemaIncompatibility(SchemaVersions{3, 3}, 3).empty());
    // A newer database whose minimum still admits this worker: fine.
    REQUIRE(WorkerSchemaCompatible(SchemaVersions{5, 3}, 3));
    REQUIRE(WorkerSchemaCompatible(SchemaVersions{5, 0}, 3));
}

TEST_CASE("ApplySchema records min_worker_version and never lowers it", "[db][schema][compat]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    auto v = pareto_nbd::ReadSchemaVersions(db);
    REQUIRE(v.version == pareto_nbd::kSchemaVersion);
    REQUIRE(v.min_worker_version == pareto_nbd::kMinWorkerSchemaVersion);
    REQUIRE(pareto_nbd::WorkerSchemaCompatible(v, pareto_nbd::kSchemaVersion));

    // A newer api_server raised the minimum: this binary's worker is refused, and re-applying
    // this binary's schema does not lower it again.
    db->execSqlSync("UPDATE schema_version SET min_worker_version = $1 WHERE id = 1",
                    pareto_nbd::kSchemaVersion + 1);
    SetRecordedVersion(db, 0);
    pareto_nbd::ApplySchema(db, kSchemaPath);
    v = pareto_nbd::ReadSchemaVersions(db);
    REQUIRE(v.min_worker_version == pareto_nbd::kSchemaVersion + 1);
    REQUIRE_FALSE(pareto_nbd::WorkerSchemaCompatible(v, pareto_nbd::kSchemaVersion));
    db->execSqlSync("UPDATE schema_version SET min_worker_version = $1 WHERE id = 1",
                    pareto_nbd::kMinWorkerSchemaVersion);
    REQUIRE(pareto_nbd::WorkerSchemaCompatible(pareto_nbd::ReadSchemaVersions(db),
                                               pareto_nbd::kSchemaVersion));
}

TEST_CASE("A database recorded at version 3 is re-applied to the current version and gets the "
          "page function",
          "[db][schema][export-key]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    REQUIRE(pareto_nbd::kSchemaVersion >= 4);
    // As left by the interim v3 (commit 2ca0415): no page function, no partial index.
    db->execSqlSync("DROP FUNCTION IF EXISTS pareto_export_page(uuid, text, uuid, integer)");
    db->execSqlSync("DROP INDEX IF EXISTS forecast_results_missing_export_key_idx");
    SetRecordedVersion(db, 3);
    pareto_nbd::ApplySchema(db, kSchemaPath);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM pg_proc WHERE proname = "
                            "'pareto_export_page'")[0]["n"]
                .as<int64_t>() == 1);
    REQUIRE(db->execSqlSync("SELECT to_regclass('forecast_results_missing_export_key_idx') "
                            "IS NOT NULL AS present")[0]["present"]
                .as<bool>());
    // A v3-built worker stays compatible with the v4 database.
    REQUIRE(pareto_nbd::WorkerSchemaCompatible(pareto_nbd::ReadSchemaVersions(db), 3));
}

TEST_CASE("The missing-export-key probes read the partial index, not the table",
          "[db][schema][export-key]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    auto plan = [&](const std::string& sql, const std::string& job_id) {
        std::string text;
        auto rows = job_id.empty() ? db->execSqlSync("EXPLAIN " + sql)
                                   : db->execSqlSync("EXPLAIN " + sql, job_id);
        for (const auto& r : rows) text += r[0].as<std::string>() + "\n";
        return text;
    };
    const std::string table_wide = plan(pareto_nbd::kMissingExportKeyProbeSql, "");
    INFO(table_wide);
    REQUIRE(table_wide.find("forecast_results_missing_export_key_idx") != std::string::npos);
    REQUIRE(table_wide.find("Seq Scan on forecast_results") == std::string::npos);
    const std::string per_job =
        plan(pareto_nbd::kExportJobProbeSql, "00000000-0000-0000-0000-000000000099");
    INFO(per_job);
    REQUIRE(per_job.find("Seq Scan on forecast_results") == std::string::npos);
    // Empty once every row has its key: a single (meta + root) page or so, however big the table.
    REQUIRE(db->execSqlSync("SELECT pg_relation_size('forecast_results_missing_export_key_idx') "
                            "<= 4 * 8192 AS tiny")[0]["tiny"]
                .as<bool>());
}

TEST_CASE("Applying schema v3 to a v2 database rewrites no existing result row",
          "[db][schema][export-key]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, kSchemaPath);
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string job_id = cleanup.Track(
        db->execSqlSync("INSERT INTO jobs (business_id, status, upload_path) "
                        "VALUES ($1::uuid, 'done', 'x') RETURNING id",
                        pareto_nbd::kDefaultBusinessId)[0]["id"]
            .as<std::string>());
    db->execSqlSync(
        "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "SELECT $1::uuid, 'mig-' || $2::text || '-' || g, $2::uuid FROM generate_series(1, 6) g",
        pareto_nbd::kDefaultBusinessId, job_id);
    // Half the rows as written before v3 (no export key), half as a v3 worker writes them.
    db->execSqlSync(
        "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
        "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params) "
        "SELECT $1::uuid, c.id, CASE WHEN right(c.external_customer_id, 1)::int <= 3 THEN NULL "
        "ELSE c.external_customer_id END, 1, 1, 1, 1, 1, '{}'::jsonb "
        "FROM customers c WHERE c.first_seen_job_id = $1::uuid",
        job_id);
    auto snapshot = [&] {
        std::string out;
        for (const auto& r : db->execSqlSync(
                 "SELECT xmin::text AS x, ctid::text AS t, "
                 "coalesce(external_customer_id, '<null>') AS e FROM forecast_results "
                 "WHERE job_id = $1::uuid ORDER BY customer_id",
                 job_id)) {
            out += r["x"].as<std::string>() + "/" + r["t"].as<std::string>() + "/" +
                   r["e"].as<std::string>() + "\n";
        }
        return out;
    };
    const std::string before = snapshot();
    REQUIRE(before.find("<null>") != std::string::npos);

    SetRecordedVersion(db, 2);  // as if this database were still at v2
    pareto_nbd::ApplySchema(db, kSchemaPath);
    REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
    // Same row versions in the same places, NULLs still NULL: the migration only touched
    // metadata (the backfill fills them later, outside the schema transaction).
    REQUIRE(snapshot() == before);
    auto nullable = db->execSqlSync(
        "SELECT is_nullable FROM information_schema.columns WHERE table_name = "
        "'forecast_results' AND column_name = 'external_customer_id' "
        "AND table_schema = current_schema()");
    REQUIRE(nullable[0]["is_nullable"].as<std::string>() == "YES");
}

// Ops hardening 2, Task 3 (schema version 5): a version-4 database gains the retention columns
// and existing rows read as legacy 'keep' rows with no expiry. Runs in a throwaway database on
// the dev server, so dropping the columns never touches the shared one's retention choices.
TEST_CASE("A version-4 database is migrated to the retention columns, legacy rows keep",
          "[db][schema][retention]") {
    auto admin = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!admin) { SKIP("Postgres not reachable"); }
    const std::string kDb = "pareto_v4_migration_test";
    auto drop = [&] { admin->execSqlSync("DROP DATABASE IF EXISTS " + kDb + " WITH (FORCE)"); };
    drop();
    struct Cleanup {
        std::function<void()> fn;
        ~Cleanup() {
            try {
                fn();
            } catch (...) {
            }
        }
    } on_exit{drop};
    admin->execSqlSync("CREATE DATABASE " + kDb);
    {
        auto db = pareto_nbd::ConnectDb(TestDsnWith({{"dbname", kDb}}));
        REQUIRE(db);
        pareto_nbd::ApplySchema(db, kSchemaPath);
        // Back to version 4: no retention columns or indexes.
        db->execSqlSync("ALTER TABLE jobs DROP COLUMN retention_mode, DROP COLUMN retention_days, "
                        "DROP COLUMN files_expire_at, DROP COLUMN files_deleted_at");
        db->execSqlSync("DROP INDEX IF EXISTS jobs_upload_path_idx");
        db->execSqlSync("DROP INDEX IF EXISTS customers_first_seen_job_id_idx");
        SetRecordedVersion(db, 4);
        const std::string id = db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, completed_at) "
            "VALUES ($1::uuid, 'done', 'uploads/legacy.csv', now()) RETURNING id",
            pareto_nbd::kDefaultBusinessId)[0]["id"].as<std::string>();

        pareto_nbd::ApplySchema(db, kSchemaPath);
        REQUIRE(pareto_nbd::CurrentSchemaVersion(db) == pareto_nbd::kSchemaVersion);
        auto row = db->execSqlSync(
            "SELECT retention_mode, retention_days, files_expire_at, files_deleted_at "
            "FROM jobs WHERE id = $1::uuid",
            id);
        REQUIRE(row[0]["retention_mode"].as<std::string>() == "keep");
        REQUIRE(row[0]["retention_days"].isNull());
        REQUIRE(row[0]["files_expire_at"].isNull());
        REQUIRE(row[0]["files_deleted_at"].isNull());
        REQUIRE_THROWS(db->execSqlSync(
            "UPDATE jobs SET retention_mode = 'archive' WHERE id = $1::uuid", id));
        REQUIRE(db->execSqlSync("SELECT to_regclass('customers_first_seen_job_id_idx') IS NOT NULL "
                                "AND to_regclass('jobs_upload_path_idx') IS NOT NULL AS ok")[0]["ok"]
                    .as<bool>());
        // A v4 worker stays allowed (it writes the rows v5 expects, see kMinWorkerSchemaVersion).
        REQUIRE(pareto_nbd::WorkerSchemaCompatible(pareto_nbd::ReadSchemaVersions(db), 4));
    }
}
