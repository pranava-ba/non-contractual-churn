#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>
#include <string>
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "test_server_fixture.hpp"

namespace {
drogon::HttpResponsePtr PostRefit(const std::string& id) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/jobs/" + id + "/refit");
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}
// The refit handler checks the original upload still exists in the test server's storage root
// (see test_server_fixture.cpp), so tests that expect a refit to be accepted must store it.
void StoreUpload(const std::string& key) {
    pareto_nbd::LocalDiskStorage("./data/test_server_uploads").Put(key, "customer_id,transaction_date\n");
}
std::string InsertJob(drogon::orm::DbClientPtr db, const std::string& status,
                      const std::string& interval_mode = "auto",
                      const std::string& upload_path = "uploads/x.csv") {
    return db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, interval_mode) "
        "VALUES ($1::uuid, $2, $3, $4) RETURNING id",
        pareto_nbd::kDefaultBusinessId, status, upload_path, interval_mode)[0]["id"].as<std::string>();
}
}  // namespace

TEST_CASE("POST /jobs/{id}/refit queues an mcmc job linked to the source", "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, "done", "parametric");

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
    REQUIRE(PostRefit("not-a-uuid")->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(PostRefit("00000000-0000-0000-0000-000000000099")->getStatusCode() == drogon::k404NotFound);
    for (const char* st : {"queued", "running", "failed"}) {
        REQUIRE(PostRefit(InsertJob(db, st))->getStatusCode() == drogon::k409Conflict);
    }
}

TEST_CASE("POST /jobs/{id}/refit refuses a duplicate while a refit is already pending",
          "[api][refit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    StoreUpload("uploads/x.csv");
    std::string src = InsertJob(db, "done");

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
    std::string src = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_method) "
        "VALUES ($1::uuid, 'done', 'uploads/x.csv', 'mcmc') RETURNING id",
        pareto_nbd::kDefaultBusinessId)[0]["id"].as<std::string>();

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
    std::string src = InsertJob(db, "done", "auto", "uploads/never-stored-refit-test.csv");

    auto resp = PostRefit(src);
    REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
    REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
            "the original upload is no longer available");

    auto n = db->execSqlSync("SELECT count(*) AS n FROM jobs WHERE source_job_id = $1::uuid", src);
    REQUIRE(n[0]["n"].as<int>() == 0);
    REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestSlowJobQueueKey).has_value());
}
