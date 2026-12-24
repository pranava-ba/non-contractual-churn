#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>

#include "pareto_nbd/db.hpp"
#include "pareto_nbd/fit_policy.hpp"
#include "pareto_nbd/queue.hpp"
#include "job_cleanup.hpp"
#include "test_server_fixture.hpp"

// Exercises the real POST /uploads handler end to end over genuine HTTP: an HTTP request in,
// a Postgres `jobs` row and a Redis queue entry out. Drives the request against the single
// shared drogon::app() instance test_server_fixture.cpp's Catch2 global listener starts once
// for this whole test binary -- that fixture already called pareto_nbd::RegisterApiRoutes, so
// /uploads is already registered with its own storage/db/redis clients.
//
// Earlier versions of this file called a hand-duplicated copy of the handler directly as a
// plain callable, because a second drogon::app() addListener/run()/quit() cycle in this
// process (on top of test_api_smoke.cpp's) wasn't safe -- confirmed empirically to either
// segfault or hit a trantor FATAL depending on test ordering. Task 6.5's shared-server fixture
// fixes that for the whole binary, so this file now does what the original plan intended: a
// real drogon::HttpClient request against a live listener, with zero duplicated handler logic.

namespace {

// Sends Content-Type: text/csv (what the frontend sends) unless content_type says otherwise;
// an empty content_type sends no Content-Type header at all.
drogon::HttpResponsePtr PostUpload(const std::string& csv_body, const std::string& query = "",
                                   const std::string& content_type = "text/csv") {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/uploads" + query);
    if (!content_type.empty()) req->setContentTypeString(content_type);
    req->setBody(csv_body);
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}

}  // namespace

TEST_CASE("POST /uploads rejects a CSV with a missing required column", "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto response = PostUpload("customer_id,amount\nA,10.0\n");  // no transaction_date

    REQUIRE(response->getStatusCode() == drogon::k400BadRequest);
    auto body = nlohmann::json::parse(response->getBody());
    REQUIRE(body["error"].get<std::string>().find("transaction_date") != std::string::npos);
}

TEST_CASE("POST /uploads accepts a valid CSV and returns a job id", "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto response = PostUpload(
        "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n");

    REQUIRE(response->getStatusCode() == drogon::k200OK);
    auto body = nlohmann::json::parse(response->getBody());
    REQUIRE(body.contains("job_id"));
    std::string job_id = cleanup.Track(body["job_id"].get<std::string>());

    // the job row exists with status queued...
    auto rows = db->execSqlSync("SELECT status FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows[0]["status"].as<std::string>() == "queued");

    // ...and the same id was actually pushed onto the Redis queue (not just that
    // EnqueueJob didn't throw).
    // The shared fixture registers /uploads against kTestJobQueueKey (never the production
    // queue a live worker consumes), so that is where this job id must have landed.
    auto dequeued = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey);
    REQUIRE(dequeued.has_value());
    REQUIRE(*dequeued == job_id);
}

TEST_CASE("POST /uploads accepts a CSV larger than Drogon's 1 MB default body limit",
          "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    // 60k rows (~1.9 MB) -- the size the final review saw rejected with 413 before the body
    // limit was raised (api_main.cpp / test_server_fixture.cpp's setClientMaxBodySize).
    std::string csv = "customer_id,transaction_date,amount\n";
    for (int i = 0; i < 60000; ++i) {
        csv += "cust-" + std::to_string(i % 20000) + ",2024-0" + std::to_string(1 + i % 9) +
               "-1" + std::to_string(i % 10) + ",12.50\n";
    }
    REQUIRE(csv.size() > 1024 * 1024);

    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/uploads");
    req->setContentTypeString("text/csv");
    req->setBody(csv);
    auto [result, response] = client->sendRequest(req, 30.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    std::string job_id = cleanup.Track(nlohmann::json::parse(response->getBody())["job_id"].get<std::string>());

    // Drain this job from the test queue so it can't be mistaken for a later test's job.
    auto dequeued = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey);
    REQUIRE(dequeued.has_value());
    REQUIRE(*dequeued == job_id);
}

namespace {

// Deletes the test queue key on construction and destruction, so a test that deliberately
// breaks it (below) can never leave it broken for later tests or later runs.
struct TestQueueKeyReset {
    explicit TestQueueKeyReset(drogon::nosql::RedisClientPtr r,
                               std::string k = pareto_nbd::kTestJobQueueKey)
        : redis(std::move(r)), key(std::move(k)) {
        Del();
    }
    ~TestQueueKeyReset() {
        try {
            Del();
        } catch (...) {
        }
    }
    void Del() {
        redis->execCommandSync<std::string>(
            [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); },
            "DEL %s", key.c_str());
    }
    drogon::nosql::RedisClientPtr redis;
    std::string key;
};

}  // namespace

TEST_CASE("POST /uploads returns 503 and marks the job failed when enqueueing fails",
          "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id;
    {
        TestQueueKeyReset reset(redis);
        // Turn the fixture's queue key into a plain string: the handler's RPUSH then gets a
        // real WRONGTYPE error reply from Redis -- the same failure path a dropped Redis
        // connection takes -- without having to stop the shared Redis server.
        redis->execCommandSync<std::string>(
            [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); },
            "SET %s %s", pareto_nbd::kTestJobQueueKey.c_str(), "not-a-list");

        auto response = PostUpload(
            "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n");
        REQUIRE(response->getStatusCode() == drogon::k503ServiceUnavailable);
        auto body = nlohmann::json::parse(response->getBody());
        REQUIRE(body.contains("error"));
        REQUIRE(body.contains("job_id"));
        job_id = cleanup.Track(body["job_id"].get<std::string>());
    }

    // The already-inserted jobs row is marked failed with a reason, not left 'queued' forever.
    auto rows =
        db->execSqlSync("SELECT status, error_reason FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows[0]["status"].as<std::string>() == "failed");
    REQUIRE_FALSE(rows[0]["error_reason"].isNull());
}

TEST_CASE("POST /uploads stores the requested fit_mode and defaults to auto", "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string csv =
        "customer_id,transaction_date,amount\n"
        "A,2024-01-01,10.0\n"
        "A,2024-01-08,5.0\n";

    auto fast = PostUpload(csv, "?fit_mode=fast");
    REQUIRE(fast->getStatusCode() == drogon::k200OK);
    auto r1 = db->execSqlSync("SELECT fit_mode FROM jobs WHERE id = $1::uuid",
                              cleanup.Track(nlohmann::json::parse(fast->getBody())["job_id"].get<std::string>()));
    REQUIRE(r1[0]["fit_mode"].as<std::string>() == "fast");

    auto dflt = PostUpload(csv);
    REQUIRE(dflt->getStatusCode() == drogon::k200OK);
    auto r2 = db->execSqlSync("SELECT fit_mode FROM jobs WHERE id = $1::uuid",
                              cleanup.Track(nlohmann::json::parse(dflt->getBody())["job_id"].get<std::string>()));
    REQUIRE(r2[0]["fit_mode"].as<std::string>() == "auto");

    // Drain the two ids this test pushed, so they don't leak to tests that dequeue next.
    REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey).has_value());
    REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey).has_value());
}

TEST_CASE("POST /uploads routes fast jobs to the fast queue and MCMC jobs to the slow queue",
          "[api][uploads][lanes]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    const std::string tiny =
        "customer_id,transaction_date,amount\n"
        "A,2024-01-01,10.0\n"
        "A,2024-01-08,5.0\n";
    std::string cohort = "customer_id,transaction_date,amount\n";
    for (size_t i = 0; i < pareto_nbd::kAutoMcmcMinCustomers; ++i) {
        cohort += "c" + std::to_string(i) + ",2024-01-01,10.0\n";
        cohort += "c" + std::to_string(i) + ",2024-01-08,5.0\n";
    }

    SECTION("fast mode lands on the fast queue only") {
        auto resp = PostUpload(tiny, "?fit_mode=fast");
        REQUIRE(resp->getStatusCode() == drogon::k200OK);
        std::string job_id = cleanup.Track(nlohmann::json::parse(resp->getBody())["job_id"].get<std::string>());
        auto fast = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey);
        REQUIRE(fast.has_value());
        REQUIRE(*fast == job_id);
        REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestSlowJobQueueKey).has_value());
    }

    SECTION("mcmc mode on a real cohort lands on the slow queue only") {
        auto resp = PostUpload(cohort, "?fit_mode=mcmc");
        REQUIRE(resp->getStatusCode() == drogon::k200OK);
        std::string job_id = cleanup.Track(nlohmann::json::parse(resp->getBody())["job_id"].get<std::string>());
        auto slow = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestSlowJobQueueKey);
        REQUIRE(slow.has_value());
        REQUIRE(*slow == job_id);
        REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey).has_value());
    }
}

TEST_CASE("POST /uploads rejects an unknown fit_mode", "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto response = PostUpload("customer_id,transaction_date\n"
                               "A,2024-01-01\n",
                               "?fit_mode=bogus");

    REQUIRE(response->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(nlohmann::json::parse(response->getBody())["error"] ==
            "fit_mode must be one of: auto, fast, mcmc");
}

TEST_CASE("POST /uploads stores the requested interval_mode and defaults to auto",
          "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string csv =
        "customer_id,transaction_date,amount\n"
        "A,2024-01-01,10.0\n"
        "A,2024-01-08,5.0\n";

    auto param = PostUpload(csv, "?interval_mode=parametric");
    REQUIRE(param->getStatusCode() == drogon::k200OK);
    auto r1 = db->execSqlSync("SELECT interval_mode FROM jobs WHERE id = $1::uuid",
                              cleanup.Track(nlohmann::json::parse(param->getBody())["job_id"].get<std::string>()));
    REQUIRE(r1[0]["interval_mode"].as<std::string>() == "parametric");

    auto none = PostUpload(csv, "?interval_mode=none");
    REQUIRE(none->getStatusCode() == drogon::k200OK);
    auto r2 = db->execSqlSync("SELECT interval_mode FROM jobs WHERE id = $1::uuid",
                              cleanup.Track(nlohmann::json::parse(none->getBody())["job_id"].get<std::string>()));
    REQUIRE(r2[0]["interval_mode"].as<std::string>() == "none");

    auto dflt = PostUpload(csv);
    REQUIRE(dflt->getStatusCode() == drogon::k200OK);
    auto r3 = db->execSqlSync("SELECT interval_mode FROM jobs WHERE id = $1::uuid",
                              cleanup.Track(nlohmann::json::parse(dflt->getBody())["job_id"].get<std::string>()));
    REQUIRE(r3[0]["interval_mode"].as<std::string>() == "auto");

    for (int i = 0; i < 3; ++i) {
        REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey).has_value());
    }
}

TEST_CASE("POST /uploads rejects an unknown interval_mode", "[api][uploads]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto response = PostUpload("customer_id,transaction_date\n"
                               "A,2024-01-01\n",
                               "?interval_mode=bogus");

    REQUIRE(response->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(nlohmann::json::parse(response->getBody())["error"] ==
            "interval_mode must be one of: auto, conformal, parametric, none");
}

// ---- Hardening Task 1 (I4): rejected uploads leave no file behind ----

namespace {

// Same relative root test_server_fixture.cpp gives the shared server's LocalDiskStorage.
size_t UploadFileCount() {
    const std::filesystem::path dir = "./data/test_server_uploads/uploads";
    if (!std::filesystem::exists(dir)) return 0;
    size_t n = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        if (e.is_regular_file()) ++n;
    }
    return n;
}

}  // namespace

TEST_CASE("POST /uploads leaves no file behind when the CSV is rejected", "[api][uploads][orphan]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    const size_t before = UploadFileCount();
    auto response = PostUpload("a,b\n1,2\n");
    REQUIRE(response->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(UploadFileCount() == before);
}

TEST_CASE("POST /uploads keeps the file when enqueueing fails, because the job row references it",
          "[api][uploads][orphan]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id;
    const size_t before = UploadFileCount();
    {
        TestQueueKeyReset reset(redis);
        redis->execCommandSync<std::string>(
            [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); },
            "SET %s %s", pareto_nbd::kTestJobQueueKey.c_str(), "not-a-list");
        auto response = PostUpload(
            "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n");
        REQUIRE(response->getStatusCode() == drogon::k503ServiceUnavailable);
        job_id = cleanup.Track(nlohmann::json::parse(response->getBody())["job_id"].get<std::string>());
    }
    auto rows = db->execSqlSync("SELECT upload_path FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(rows.size() == 1);
    REQUIRE(UploadFileCount() == before + 1);
    REQUIRE(std::filesystem::exists("./data/test_server_uploads/" +
                                    rows[0]["upload_path"].as<std::string>()));
}

TEST_CASE("POST /uploads stores the cohort size on the job", "[api][uploads][m1]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto response = PostUpload(
        "customer_id,transaction_date,amount\n"
        "A,2024-01-01,10.0\nA,2024-01-08,5.0\nB,2024-01-02,3.0\nC,2024-01-03,4.0\n",
        "?fit_mode=fast");
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    std::string job_id =
        cleanup.Track(nlohmann::json::parse(response->getBody())["job_id"].get<std::string>());
    auto dequeued = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey);
    REQUIRE(dequeued.has_value());
    REQUIRE(*dequeued == job_id);

    auto rows = db->execSqlSync("SELECT n_customers FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(rows[0]["n_customers"].as<int>() == 3);
}

// ---- Hardening Task 3 (audit I7): uploads must declare Content-Type: text/csv ----

TEST_CASE("POST /uploads rejects a body that is not declared as text/csv with 415",
          "[api][uploads][i7]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string csv =
        "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n";

    // text/plain (and the two form types) are what a cross-origin page can send without a
    // CORS preflight.
    const size_t before = UploadFileCount();
    for (const std::string ct : {"text/plain", "application/x-www-form-urlencoded",
                                 "multipart/form-data; boundary=x", ""}) {
        INFO("content-type '" << ct << "'");
        auto resp = PostUpload(csv, "", ct);
        REQUIRE(resp->getStatusCode() == drogon::k415UnsupportedMediaType);
        REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
                "request body must be sent with Content-Type: text/csv");
    }
    REQUIRE(UploadFileCount() == before);
    REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey).has_value());

    // Parameters and letter case do not matter.
    auto ok = PostUpload(csv, "?fit_mode=fast", "Text/CSV; charset=utf-8");
    REQUIRE(ok->getStatusCode() == drogon::k200OK);
    auto dequeued = pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey);
    REQUIRE(dequeued.has_value());
    REQUIRE(*dequeued == cleanup.Track(nlohmann::json::parse(ok->getBody())["job_id"].get<std::string>()));
}

// ---- Hardening Task 3 (API minors): the slow-lane twin of the fast-lane 503 test ----

TEST_CASE("POST /uploads returns 503 and marks the job failed when the slow lane enqueue fails",
          "[api][uploads][lanes]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string cohort = "customer_id,transaction_date,amount\n";
    for (size_t i = 0; i < pareto_nbd::kAutoMcmcMinCustomers; ++i) {
        cohort += "c" + std::to_string(i) + ",2024-01-01,10.0\n";
        cohort += "c" + std::to_string(i) + ",2024-01-08,5.0\n";
    }

    std::string job_id;
    {
        TestQueueKeyReset reset(redis, pareto_nbd::kTestSlowJobQueueKey);
        // Same trick as the fast-lane test: RPUSH on the slow key gets a WRONGTYPE reply.
        redis->execCommandSync<std::string>(
            [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); },
            "SET %s %s", pareto_nbd::kTestSlowJobQueueKey.c_str(), "not-a-list");

        auto response = PostUpload(cohort, "?fit_mode=mcmc");
        REQUIRE(response->getStatusCode() == drogon::k503ServiceUnavailable);
        auto body = nlohmann::json::parse(response->getBody());
        REQUIRE(body["error"] == "job queue unavailable, please retry");
        job_id = cleanup.Track(body["job_id"].get<std::string>());
    }

    auto rows =
        db->execSqlSync("SELECT status, error_reason FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows[0]["status"].as<std::string>() == "failed");
    REQUIRE_FALSE(rows[0]["error_reason"].isNull());
    // Nothing reached the fast lane either.
    REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey).has_value());
}

// ---- Ops hardening 2, Task 3: the retention choice ----

TEST_CASE("POST /uploads stores the retention choice, defaulting to the server's keep days",
          "[api][uploads][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, "./data/test_server_uploads");
    const std::string csv =
        "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n";
    auto stored = [&](const std::string& query) {
        auto resp = PostUpload(csv, query);
        REQUIRE(resp->getStatusCode() == drogon::k200OK);
        const std::string id =
            cleanup.Track(nlohmann::json::parse(resp->getBody())["job_id"].get<std::string>());
        REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey) == id);
        auto row = db->execSqlSync(
            "SELECT retention_mode, retention_days, files_expire_at, files_deleted_at "
            "FROM jobs WHERE id = $1::uuid",
            id);
        REQUIRE(row[0]["files_expire_at"].isNull());  // set when the job finishes
        REQUIRE(row[0]["files_deleted_at"].isNull());
        return std::make_pair(row[0]["retention_mode"].as<std::string>(),
                              row[0]["retention_days"].isNull()
                                  ? -1
                                  : row[0]["retention_days"].as<int>());
    };
    // The shared test server runs with the default settings (30 days, at most 365).
    REQUIRE(stored("") == std::make_pair(std::string("keep"), 30));
    REQUIRE(stored("?retention=keep") == std::make_pair(std::string("keep"), 30));
    REQUIRE(stored("?retention=keep&retention_days=7") == std::make_pair(std::string("keep"), 7));
    REQUIRE(stored("?retention_days=365") == std::make_pair(std::string("keep"), 365));
    REQUIRE(stored("?retention=delete") == std::make_pair(std::string("delete"), -1));
}

TEST_CASE("POST /uploads rejects an invalid retention choice before storing anything",
          "[api][uploads][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, "./data/test_server_uploads");
    const std::string csv =
        "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n";
    const size_t before = UploadFileCount();
    struct Case {
        const char* query;
        const char* error;
    };
    for (const Case c : {
             Case{"?retention=forever", "retention must be keep or delete"},
             Case{"?retention=keep&retention_days=0",
                  "retention_days must be an integer between 1 and 365"},
             Case{"?retention_days=366", "retention_days must be an integer between 1 and 365"},
             Case{"?retention_days=abc", "retention_days must be an integer between 1 and 365"},
             Case{"?retention=delete&retention_days=5",
                  "retention_days is only allowed with retention=keep"},
         }) {
        INFO(c.query);
        auto resp = PostUpload(csv, c.query);
        if (resp->getStatusCode() == drogon::k200OK) {  // wrongly accepted: still clean up
            cleanup.Track(nlohmann::json::parse(resp->getBody())["job_id"].get<std::string>());
            (void)pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey);
        }
        REQUIRE(resp->getStatusCode() == drogon::k400BadRequest);
        REQUIRE(nlohmann::json::parse(resp->getBody())["error"] == c.error);
    }
    REQUIRE(UploadFileCount() == before);
    REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey).has_value());
}

TEST_CASE("POST /uploads stores the forecast name, with a dated fallback", "[api][uploads][names]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string csv =
        "customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n";
    // setPath would percent-encode the query, so the name goes in as a parameter.
    auto upload = [&](const std::string* name) {
        auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPathEncode(false);
        req->setPath("/uploads" + (name ? "?name=" + *name : std::string()));
        req->setContentTypeString("text/csv");
        req->setBody(csv);
        auto [result, response] = client->sendRequest(req, 5.0);
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(response->getStatusCode() == drogon::k200OK);
        const std::string id =
            cleanup.Track(nlohmann::json::parse(response->getBody())["job_id"].get<std::string>());
        pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey);
        pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestSlowJobQueueKey);
        return db->execSqlSync("SELECT COALESCE(name, '<null>') AS n FROM jobs WHERE id = $1::uuid",
                               id)[0]["n"].as<std::string>();
    };
    const std::string encoded = "D%C3%A9cembre%202024";
    const std::string bad = "%FF%FE";
    REQUIRE(upload(&encoded) == "D\xc3\xa9" "cembre 2024");
    REQUIRE(upload(&bad) == "<null>");
    REQUIRE(upload(nullptr) == "<null>");
}
