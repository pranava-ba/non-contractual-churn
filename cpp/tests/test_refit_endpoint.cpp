#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>
#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "job_cleanup.hpp"
#include "test_server_fixture.hpp"

namespace {
// Sends the X-Pareto-Client: ui header the frontend adds (the refit route requires it)
// unless with_client_header is false.
drogon::HttpResponsePtr PostRefit(const std::string& id, bool with_client_header = true) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/jobs/" + id + "/refit");
    if (with_client_header) req->addHeader("X-Pareto-Client", "ui");
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}
// The refit handler checks the original upload still exists in the test server's storage root
// (see test_server_fixture.cpp), so tests that expect a refit to be accepted must store it.
void StoreUpload(const std::string& key) {
    pareto_nbd::LocalDiskStorage("./data/test_server_uploads").Put(key, "customer_id,transaction_date\n");
}
// Refit jobs created from a tracked job are deleted with it (ScopedJobCleanup follows
// source_job_id), so tests only track the source rows they insert.
std::string InsertJob(drogon::orm::DbClientPtr db, pareto_nbd::test::ScopedJobCleanup& cleanup,
                      const std::string& status, const std::string& interval_mode = "auto",
                      const std::string& upload_path = "uploads/x.csv") {
    return cleanup.Track(db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, interval_mode) "
        "VALUES ($1::uuid, $2, $3, $4) RETURNING id",
        pareto_nbd::kDefaultBusinessId, status, upload_path, interval_mode)[0]["id"].as<std::string>());
}
}  // namespace

TEST_CASE("POST /jobs/{id}/refit queues an mcmc job linked to the source", "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, cleanup, "done", "parametric");

    auto resp = PostRefit(src);
    if (resp->getStatusCode() == drogon::k503ServiceUnavailable) { SKIP("Redis not reachable"); }
    REQUIRE(resp->getStatusCode() == drogon::k200OK);
    std::string new_id = nlohmann::json::parse(resp->getBody())["job_id"];
    REQUIRE(new_id != src);

    auto row = db->execSqlSync(
        "SELECT status, fit_mode, interval_mode, source_job_id::text AS src, upload_path FROM jobs WHERE id=$1::uuid", new_id);
    REQUIRE(row[0]["status"].as<std::string>() == "queued");
    REQUIRE(row[0]["fit_mode"].as<std::string>() == "mcmc");
    REQUIRE(row[0]["interval_mode"].as<std::string>() == "parametric");
    REQUIRE(row[0]["src"].as<std::string>() == src);
    REQUIRE(row[0]["upload_path"].as<std::string>() == "uploads/x.csv");

    // Refits are always MCMC, so the new job went onto the test slow queue. Consume it so it
    // can't leak to later tests.
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    auto dequeued = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestSlowJobQueueKey);
    REQUIRE(dequeued.has_value());
    REQUIRE(*dequeued == new_id);
}

TEST_CASE("POST /jobs/{id}/refit rejects bad, unknown and unfinished jobs", "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    REQUIRE(PostRefit("not-a-uuid")->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(PostRefit("00000000-0000-0000-0000-000000000099")->getStatusCode() == drogon::k404NotFound);
    for (const char* st : {"queued", "running", "failed"}) {
        auto resp = PostRefit(InsertJob(db, cleanup, st));
        REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
        REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
                "only a finished job can be refit");
    }
}

TEST_CASE("POST /jobs/{id}/refit refuses a duplicate while a refit is already pending",
          "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, cleanup, "done");

    auto first = PostRefit(src);
    REQUIRE(first->getStatusCode() == drogon::k200OK);
    auto second = PostRefit(src);
    REQUIRE(second->getStatusCode() == drogon::k409Conflict);
    REQUIRE(nlohmann::json::parse(second->getBody())["error"] ==
            "a refit of this job is already in progress");

    auto n = db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid", src);
    REQUIRE(n[0]["n"].as<int>() == 1);
    REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestSlowJobQueueKey).has_value());
}

TEST_CASE("POST /jobs/{id}/refit refuses a job that was already fitted with MCMC", "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    std::string src = cleanup.Track(db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_method) "
        "VALUES ($1::uuid, 'done', 'uploads/x.csv', 'mcmc') RETURNING id",
        pareto_nbd::kDefaultBusinessId)[0]["id"].as<std::string>());

    auto resp = PostRefit(src);
    REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
    REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
            "this job was already fitted with high-precision MCMC");
}

TEST_CASE("POST /jobs/{id}/refit returns 409 when the original upload is gone", "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    std::string src = InsertJob(db, cleanup, "done", "auto", "uploads/never-stored-refit-test.csv");

    auto resp = PostRefit(src);
    REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
    REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
            "the original upload is no longer available");

    auto n = db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid", src);
    REQUIRE(n[0]["n"].as<int>() == 0);
    REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestSlowJobQueueKey).has_value());
}

// ---------------------------------------------------------------------------------------------
// Hardening Task 2 (M1): one pending refit enforced by the database, size gate, n_customers.
// ---------------------------------------------------------------------------------------------

namespace {
std::string InsertDoneJobWithSize(drogon::orm::DbClientPtr db,
                                  pareto_nbd::test::ScopedJobCleanup& cleanup,
                                  const std::string& upload_path, int n_customers) {
    return cleanup.Track(db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, n_customers) "
        "VALUES ($1::uuid, 'done', $2, $3::int) RETURNING id",
        pareto_nbd::kDefaultBusinessId, upload_path, n_customers)[0]["id"].as<std::string>());
}
// Thread-safe variant of PostRefit (no Catch2 assertions off the main thread): the status code,
// or 0 when the request itself failed.
int PostRefitStatus(const std::string& id) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/jobs/" + id + "/refit");
    req->addHeader("X-Pareto-Client", "ui");
    auto [result, response] = client->sendRequest(req, 10.0);
    if (result != drogon::ReqResult::Ok) return 0;
    return static_cast<int>(response->getStatusCode());
}
}  // namespace

TEST_CASE("the database allows at most one pending refit per source job", "[api][refit][m1]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    std::string src = InsertJob(db, cleanup, "done");
    auto insert_refit = [&](const std::string& status) {
        db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, fit_mode, source_job_id) "
            "VALUES ($1::uuid, $2, 'uploads/x.csv', 'mcmc', $3::uuid)",
            pareto_nbd::kDefaultBusinessId, status, src);
    };
    insert_refit("done");    // finished refits never count
    insert_refit("failed");
    insert_refit("queued");
    REQUIRE_THROWS(insert_refit("queued"));
    REQUIRE_THROWS(insert_refit("running"));
}

TEST_CASE("concurrent refit requests queue exactly one refit", "[api][refit][m1]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, cleanup, "done");

    constexpr int kRequests = 8;
    std::vector<int> codes(kRequests, -1);
    std::vector<std::thread> threads;
    for (int i = 0; i < kRequests; ++i) {
        threads.emplace_back([&, i] { codes[i] = PostRefitStatus(src); });
    }
    for (auto& t : threads) t.join();
    // Drain whatever was queued before asserting.
    int queued = 0;
    while (pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestSlowJobQueueKey)) ++queued;

    int ok = 0, conflict = 0;
    for (int c : codes) {
        if (c == 200) ++ok;
        else if (c == 409) ++conflict;
    }
    REQUIRE(ok == 1);
    REQUIRE(conflict == kRequests - 1);
    REQUIRE(queued == 1);
    auto n = db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid", src);
    REQUIRE(n[0]["n"].as<int>() == 1);
}

TEST_CASE("POST /jobs/{id}/refit refuses a cohort above the MCMC size limit", "[api][refit][m1]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");

    std::string big = InsertDoneJobWithSize(db, cleanup, "uploads/x.csv", 20001);
    auto resp = PostRefit(big);
    REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
    REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
            "this cohort is too large for the high-precision fit");
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid",
                            big)[0]["n"].as<int>() == 0);

    // Exactly at the limit is still allowed, and the refit inherits the cohort size.
    std::string edge = InsertDoneJobWithSize(db, cleanup, "uploads/x.csv", 20000);
    auto ok = PostRefit(edge);
    REQUIRE(ok->getStatusCode() == drogon::k200OK);
    std::string new_id = nlohmann::json::parse(ok->getBody())["job_id"];
    REQUIRE(db->execSqlSync("SELECT n_customers FROM jobs WHERE id = $1::uuid",
                            new_id)[0]["n_customers"].as<int>() == 20000);
    auto dequeued = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestSlowJobQueueKey);
    REQUIRE(dequeued.has_value());
    REQUIRE(*dequeued == new_id);
}

TEST_CASE("a failed refit INSERT is a 409 exactly when a refit is pending", "[api][refit][m1]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    std::string src = InsertJob(db, cleanup, "done");
    const std::string named = std::string("ERROR:  duplicate key value violates unique constraint \"") +
                              pareto_nbd::kPendingRefitIndex + "\"";
    const std::string other = "ERROR:  something else went wrong";

    // The index name in the message is enough on its own.
    REQUIRE(pareto_nbd::IsPendingRefitConflict(db, src, named));
    // Otherwise (e.g. a localised or reworded message) the database is asked directly.
    REQUIRE_FALSE(pareto_nbd::IsPendingRefitConflict(db, src, other));
    db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode, source_job_id) "
        "VALUES ($1::uuid, 'queued', 'uploads/x.csv', 'mcmc', $2::uuid)",
        pareto_nbd::kDefaultBusinessId, src);
    REQUIRE(pareto_nbd::IsPendingRefitConflict(db, src, other));
    db->execSqlSync("UPDATE jobs SET status = 'failed' WHERE source_job_id = $1::uuid", src);
}

// ---- Hardening Task 3 (audit I7): the refit route requires X-Pareto-Client: ui ----

TEST_CASE("POST /jobs/{id}/refit without the X-Pareto-Client header is refused with 403",
          "[api][refit][i7]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, cleanup, "done");

    // A cross-origin page can POST here without a preflight, but cannot add a custom header.
    auto resp = PostRefit(src, /*with_client_header=*/false);
    REQUIRE(resp->getStatusCode() == drogon::k403Forbidden);
    REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
            "missing or invalid X-Pareto-Client header");

    // A wrong value is refused the same way.
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/jobs/" + src + "/refit");
    req->addHeader("X-Pareto-Client", "evil");
    auto [result, wrong] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    REQUIRE(wrong->getStatusCode() == drogon::k403Forbidden);

    // Nothing was inserted or queued.
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid",
                            src)[0]["n"].as<int>() == 0);
    REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestSlowJobQueueKey).has_value());
}

// ---- Ops hardening 2, Task 3: retention ----

TEST_CASE("POST /jobs/{id}/refit is refused once the job's files were deleted",
          "[api][refit][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // The file is even still there (another job may share it): the job's own record decides.
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, cleanup, "done");
    db->execSqlSync("UPDATE jobs SET files_deleted_at = now() WHERE id = $1::uuid", src);

    auto resp = PostRefit(src);
    REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
    REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
            "the original upload is no longer available");
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid",
                            src)[0]["n"].as<int>() == 0);
}

TEST_CASE("A refit inherits its source's retention choice", "[api][refit][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, cleanup, "done");
    db->execSqlSync("UPDATE jobs SET retention_days = 12 WHERE id = $1::uuid", src);

    auto resp = PostRefit(src);
    REQUIRE(resp->getStatusCode() == drogon::k200OK);
    const std::string refit = nlohmann::json::parse(resp->getBody())["job_id"];
    REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestSlowJobQueueKey) == refit);
    auto row = db->execSqlSync(
        "SELECT retention_mode, retention_days FROM jobs WHERE id = $1::uuid", refit);
    REQUIRE(row[0]["retention_mode"].as<std::string>() == "keep");
    REQUIRE(row[0]["retention_days"].as<int>() == 12);
}

TEST_CASE("a refit is named after its source", "[api][refit][names]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    StoreUpload("uploads/x.csv");
    const std::string src = InsertJob(db, cleanup, "done");
    db->execSqlSync("UPDATE jobs SET name = 'A' WHERE id = $1::uuid", src);
    auto resp = PostRefit(src);
    REQUIRE(resp->getStatusCode() == drogon::k200OK);
    const std::string id = nlohmann::json::parse(resp->getBody())["job_id"];
    REQUIRE(db->execSqlSync("SELECT name FROM jobs WHERE id = $1::uuid", id)[0]["name"]
                .as<std::string>() == "A (high precision)");
    pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestSlowJobQueueKey);
}
