#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>

#include <drogon/utils/Utilities.h>

#include <string>

#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/storage.hpp"
#include "job_cleanup.hpp"
#include "test_server_fixture.hpp"

// Exercises the real GET /jobs/{id} handler end to end over genuine HTTP, against the single
// shared drogon::app() instance test_server_fixture.cpp's Catch2 global listener starts once
// for this whole test binary (see test_uploads_endpoint.cpp for the full history of why this
// shared-server pattern replaced each file starting its own server). That fixture already
// called pareto_nbd::RegisterApiRoutes, so /jobs/{id} is already registered with its own db
// client -- this file duplicates none of the handler's logic.

namespace {

drogon::HttpResponsePtr GetJob(const std::string& job_id) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/jobs/" + job_id);
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}

}  // namespace

TEST_CASE("GET /jobs/{id} returns status for a known job, 404 for an unknown one",
          "[api][jobs]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) VALUES ($1::uuid, 'done', 'x') "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    std::string job_id = cleanup.Track(rows[0]["id"].as<std::string>());

    auto response1 = GetJob(job_id);
    REQUIRE(response1->getStatusCode() == drogon::k200OK);
    auto body1 = nlohmann::json::parse(response1->getBody());
    REQUIRE(body1["id"] == job_id);
    REQUIRE(body1["status"] == "done");
    REQUIRE(body1["error_reason"].is_null());

    auto response2 = GetJob("00000000-0000-0000-0000-000000000099");
    REQUIRE(response2->getStatusCode() == drogon::k404NotFound);
}

TEST_CASE("GET /jobs/{id} returns 400 for a malformed id, never touching the database",
          "[api][jobs]") {
    auto response = GetJob("not-a-valid-uuid");
    REQUIRE(response->getStatusCode() == drogon::k400BadRequest);
    auto body = nlohmann::json::parse(response->getBody());
    REQUIRE(body["error"] == "invalid job id format");
}

TEST_CASE("GET /jobs/{id} includes the fit fields", "[api][jobs]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode, fit_method, fit_note, "
        "interval_mode, interval_method, interval_note) "
        "VALUES ($1::uuid, 'done', 'x', 'mcmc', 'amortized', 'fell back', "
        "'conformal', 'conformal', 'n') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    auto body =
        nlohmann::json::parse(GetJob(cleanup.Track(rows[0]["id"].as<std::string>()))->getBody());
    REQUIRE(body["fit_mode"] == "mcmc");
    REQUIRE(body["fit_method"] == "amortized");
    REQUIRE(body["fit_note"] == "fell back");
    REQUIRE(body["source_job_id"].is_null());
    REQUIRE(body["interval_mode"] == "conformal");
    REQUIRE(body["interval_method"] == "conformal");
    REQUIRE(body["interval_note"] == "n");
}

TEST_CASE("GET /jobs/{id} returns null interval method/note for a fresh queued job",
          "[api][jobs]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', 'x') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    auto body =
        nlohmann::json::parse(GetJob(cleanup.Track(rows[0]["id"].as<std::string>()))->getBody());
    REQUIRE(body["interval_mode"] == "auto");
    REQUIRE(body["interval_method"].is_null());
    REQUIRE(body["interval_note"].is_null());
}

TEST_CASE("GET /jobs/{id} reports n_customers and whether a refit is possible", "[api][jobs][m1]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // NULL n_customers / fit_method are bound as NULL text and cast.
    auto insert = [&](const std::string& status, const std::string& fit_method,
                      const std::string& n_customers) {
        return cleanup.Track(db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, fit_method, n_customers) "
            "VALUES ($1::uuid, $2, 'x', NULLIF($3, ''), NULLIF($4, '')::int) RETURNING id",
            pareto_nbd::kDefaultBusinessId, status, fit_method, n_customers)[0]["id"]
            .as<std::string>());
    };
    auto body_of = [](const std::string& id) {
        return nlohmann::json::parse(GetJob(id)->getBody());
    };

    SECTION("a finished amortized job within the size limit can be refit") {
        auto body = body_of(insert("done", "amortized", "500"));
        REQUIRE(body["n_customers"] == 500);
        REQUIRE(body["can_refit"] == true);
    }
    SECTION("a legacy job without a stored size can still be refit") {
        auto body = body_of(insert("done", "amortized", ""));
        REQUIRE(body["n_customers"].is_null());
        REQUIRE(body["can_refit"] == true);
    }
    SECTION("an unfinished job cannot") {
        for (const char* st : {"queued", "running", "failed"}) {
            INFO(st);
            REQUIRE(body_of(insert(st, "", "500"))["can_refit"] == false);
        }
    }
    SECTION("an MCMC-fitted job cannot") {
        REQUIRE(body_of(insert("done", "mcmc", "500"))["can_refit"] == false);
    }
    SECTION("a cohort above the MCMC limit cannot") {
        auto body = body_of(insert("done", "amortized", "20001"));
        REQUIRE(body["n_customers"] == 20001);
        REQUIRE(body["can_refit"] == false);
        REQUIRE(body_of(insert("done", "amortized", "20000"))["can_refit"] == true);
    }
    SECTION("a job with a refit already pending cannot") {
        std::string src = insert("done", "amortized", "500");
        db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, fit_mode, source_job_id) "
            "VALUES ($1::uuid, 'queued', 'x', 'mcmc', $2::uuid)",
            pareto_nbd::kDefaultBusinessId, src);
        REQUIRE(body_of(src)["can_refit"] == false);
    }
}

TEST_CASE("GET /jobs/{id} exposes has_clv: stored value, legacy fallback, null until done",
          "[api][jobs][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    auto insert = [&](const std::string& status, const std::string& has_clv) {
        return cleanup.Track(db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, has_clv) "
            "VALUES ($1::uuid, $2, 'x', NULLIF($3, '')::boolean) RETURNING id",
            pareto_nbd::kDefaultBusinessId, status, has_clv)[0]["id"]
            .as<std::string>());
    };
    auto body_of = [](const std::string& id) {
        return nlohmann::json::parse(GetJob(id)->getBody());
    };
    REQUIRE(body_of(insert("done", "true"))["has_clv"] == true);
    REQUIRE(body_of(insert("done", "false"))["has_clv"] == false);
    // Not finished: unknown, so null.
    REQUIRE(body_of(insert("queued", ""))["has_clv"].is_null());
    REQUIRE(body_of(insert("failed", ""))["has_clv"].is_null());

    // Legacy done rows (has_clv NULL): treated as quality_counts.ok > 0, like the old frontend.
    auto add_row = [&](const std::string& job_id, const std::string& quality) {
        auto cust = db->execSqlSync(
            "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
            "VALUES ($1::uuid, $2, $3::uuid) RETURNING id",
            pareto_nbd::kDefaultBusinessId, "legacy-" + job_id, job_id);
        db->execSqlSync(
            "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
            "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params, "
            "data_quality) "
            "SELECT $1::uuid, c.id, c.external_customer_id, 1, 0.5, 1, 1, 1, '{}'::jsonb, $3 "
            "FROM customers c WHERE c.id = $2::uuid",
            job_id, cust[0]["id"].as<std::string>(), quality);
    };
    const std::string legacy_ok = insert("done", "");
    add_row(legacy_ok, "ok");
    REQUIRE(body_of(legacy_ok)["has_clv"] == true);
    const std::string legacy_none = insert("done", "");
    add_row(legacy_none, "insufficient_history");
    REQUIRE(body_of(legacy_none)["has_clv"] == false);
}

// ---- Ops hardening 2, Task 3: retention fields and DELETE /jobs/{id} ----

namespace {

drogon::HttpResponsePtr DeleteJob(const std::string& job_id, bool with_client_header = true) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Delete);
    req->setPath("/jobs/" + job_id);
    if (with_client_header) req->addHeader("X-Pareto-Client", "ui");
    auto [result, response] = client->sendRequest(req, 10.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}

drogon::HttpResponsePtr GetPath(const std::string& path) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath(path);
    auto [result, response] = client->sendRequest(req, 10.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}

const char* const kServerRoot = "./data/test_server_uploads";

std::string InsertPlainJob(const drogon::orm::DbClientPtr& db,
                           pareto_nbd::test::ScopedJobCleanup& cleanup, const std::string& status,
                           const std::string& upload_path = "x") {
    return cleanup.Track(db->execSqlSync("INSERT INTO jobs (business_id, status, upload_path) "
                                         "VALUES ($1::uuid, $2, $3) RETURNING id",
                                         pareto_nbd::kDefaultBusinessId, status, upload_path)[0]["id"]
                             .as<std::string>());
}

}  // namespace

TEST_CASE("GET /jobs/{id} reports the retention fields", "[api][jobs][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    SECTION("a legacy row: keep, no days, no dates") {
        auto body = nlohmann::json::parse(GetJob(InsertPlainJob(db, cleanup, "done"))->getBody());
        REQUIRE(body["retention_mode"] == "keep");
        REQUIRE(body["retention_days"].is_null());
        REQUIRE(body["files_expire_at"].is_null());
        REQUIRE(body["files_deleted_at"].is_null());
        REQUIRE(body["can_refit"] == true);
    }
    SECTION("stored values, as ISO-8601 UTC strings") {
        auto id = InsertPlainJob(db, cleanup, "done");
        db->execSqlSync(
            "UPDATE jobs SET retention_mode = 'keep', retention_days = 7, "
            "files_expire_at = '2026-01-02 03:04:05+00', "
            "files_deleted_at = '2026-01-03 00:00:00+00' WHERE id = $1::uuid",
            id);
        auto body = nlohmann::json::parse(GetJob(id)->getBody());
        REQUIRE(body["retention_mode"] == "keep");
        REQUIRE(body["retention_days"] == 7);
        REQUIRE(body["files_expire_at"] == "2026-01-02T03:04:05Z");
        REQUIRE(body["files_deleted_at"] == "2026-01-03T00:00:00Z");
        // Its upload is gone, so it cannot be refit.
        REQUIRE(body["can_refit"] == false);
    }
    SECTION("delete mode") {
        auto id = InsertPlainJob(db, cleanup, "queued");
        db->execSqlSync("UPDATE jobs SET retention_mode = 'delete' WHERE id = $1::uuid", id);
        auto body = nlohmann::json::parse(GetJob(id)->getBody());
        REQUIRE(body["retention_mode"] == "delete");
        REQUIRE(body["retention_days"].is_null());
    }
}

TEST_CASE("DELETE /jobs/{id} guards: header, id format, unknown job, unfinished job",
          "[api][jobs][delete]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string done = InsertPlainJob(db, cleanup, "done");

    auto no_header = DeleteJob(done, false);
    REQUIRE(no_header->getStatusCode() == drogon::k403Forbidden);
    REQUIRE(nlohmann::json::parse(no_header->getBody())["error"] ==
            "missing or invalid X-Pareto-Client header");
    REQUIRE(GetJob(done)->getStatusCode() == drogon::k200OK);  // nothing deleted

    REQUIRE(DeleteJob("not-a-uuid")->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(DeleteJob("00000000-0000-0000-0000-0000000000b2")->getStatusCode() ==
            drogon::k404NotFound);
    for (const char* st : {"queued", "running"}) {
        INFO(st);
        const std::string id = InsertPlainJob(db, cleanup, st);
        auto resp = DeleteJob(id);
        REQUIRE(resp->getStatusCode() == drogon::k409Conflict);
        REQUIRE(nlohmann::json::parse(resp->getBody())["error"] ==
                "the job is still being processed");
        REQUIRE(GetJob(id)->getStatusCode() == drogon::k200OK);
    }
}

TEST_CASE("DELETE /jobs/{id} removes a finished job, its results and its upload",
          "[api][jobs][delete]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kServerRoot);
    pareto_nbd::LocalDiskStorage storage(kServerRoot);
    const std::string key = "uploads/" + drogon::utils::getUuid() + ".csv";
    storage.Put(key, "customer_id,transaction_date\n");
    const std::string id = InsertPlainJob(db, cleanup, "done", key);
    db->execSqlSync("UPDATE jobs SET has_clv = false WHERE id = $1::uuid", id);
    db->execSqlSync(
        "WITH c AS (INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "VALUES ($1::uuid, $2, $3::uuid) RETURNING id, external_customer_id) "
        "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
        "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params) "
        "SELECT $3::uuid, c.id, c.external_customer_id, 1, 0.5, 0, 0, 0, '{}'::jsonb FROM c",
        pareto_nbd::kDefaultBusinessId, "del-" + id, id);
    // While the job row exists everything is served, whether its upload is deleted or not.
    db->execSqlSync("UPDATE jobs SET files_deleted_at = now() WHERE id = $1::uuid", id);
    REQUIRE(GetPath("/jobs/" + id + "/results")->getStatusCode() == drogon::k200OK);
    REQUIRE(GetPath("/jobs/" + id + "/summary")->getStatusCode() == drogon::k200OK);
    REQUIRE(GetPath("/jobs/" + id + "/export.csv")->getStatusCode() == drogon::k200OK);
    db->execSqlSync("UPDATE jobs SET files_deleted_at = NULL WHERE id = $1::uuid", id);

    auto resp = DeleteJob(id);
    REQUIRE(resp->getStatusCode() == drogon::k200OK);
    REQUIRE(nlohmann::json::parse(resp->getBody()) == nlohmann::json{{"deleted", true}});
    REQUIRE(GetJob(id)->getStatusCode() == drogon::k404NotFound);
    REQUIRE(GetPath("/jobs/" + id + "/results")->getStatusCode() == drogon::k404NotFound);
    REQUIRE_FALSE(storage.Exists(key));
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM customers WHERE external_customer_id = $1",
                            "del-" + id)[0]["n"]
                .as<int64_t>() == 0);
    // Deleting it again: it is gone.
    REQUIRE(DeleteJob(id)->getStatusCode() == drogon::k404NotFound);
}

namespace {
drogon::HttpResponsePtr ListJobs(const std::string& query) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPathEncode(false);
    req->setPath("/jobs" + query);
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}
}  // namespace

TEST_CASE("CleanJobName trims, drops controls, caps at 120 bytes and rejects bad UTF-8",
          "[api][jobs][names]") {
    using pareto_nbd::CleanJobName;
    REQUIRE(CleanJobName("  Q3 sales\n") == "Q3 sales");
    REQUIRE(CleanJobName("   ") == "");
    REQUIRE(CleanJobName("\xff\xfe") == "");
    REQUIRE(CleanJobName("\xc3") == "");
    REQUIRE(CleanJobName("\xed\xa0\x80") == "");  // a UTF-16 surrogate
    std::string accents;
    for (int i = 0; i < 100; ++i) accents += "\xc3\xa9";
    REQUIRE(CleanJobName(accents) == accents.substr(0, 120));
    REQUIRE(CleanJobName("a" + accents) == "a" + accents.substr(0, 118));
    REQUIRE(CleanJobName("\xf0\x9f\x93\x88 up") == "\xf0\x9f\x93\x88 up");
}

TEST_CASE("GET /jobs lists forecasts newest first with names", "[api][jobs][names]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // Far-future timestamps keep these three at the top of a shared dev database.
    auto insert = [&](const std::string& name, const std::string& created) {
        return cleanup.Track(db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, name, created_at) VALUES "
            "($1::uuid, 'done', 'x', NULLIF($2, ''), $3::timestamptz) RETURNING id",
            pareto_nbd::kDefaultBusinessId, name, created)[0]["id"].as<std::string>());
    };
    const auto oldest = insert("oldest", "2999-01-01T00:00:00Z");
    const auto unnamed = insert("", "2999-01-02T00:00:00Z");
    const auto newest = insert("newest", "2999-01-03T00:00:00Z");

    auto response = ListJobs("?page_size=2");
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    auto body = nlohmann::json::parse(response->getBody());
    REQUIRE(body["total"].get<int64_t>() >= 3);
    REQUIRE(body["jobs"].size() == 2);
    REQUIRE(body["jobs"][0]["id"] == newest);
    REQUIRE(body["jobs"][0]["name"] == "newest");
    REQUIRE(body["jobs"][0]["status"] == "done");
    REQUIRE(body["jobs"][0]["created_at"] == "2999-01-03T00:00:00Z");
    REQUIRE(body["jobs"][0]["n_customers"].is_null());
    REQUIRE(body["jobs"][1]["id"] == unnamed);
    REQUIRE(body["jobs"][1]["name"] == "Forecast 2999-01-02");

    auto page2 = nlohmann::json::parse(ListJobs("?page_size=2&page=2")->getBody());
    REQUIRE(page2["jobs"][0]["id"] == oldest);
    REQUIRE(nlohmann::json::parse(GetJob(unnamed)->getBody())["name"] == "Forecast 2999-01-02");
    REQUIRE(ListJobs("?page=0")->getStatusCode() == drogon::k400BadRequest);
    REQUIRE(ListJobs("?page_size=x")->getStatusCode() == drogon::k400BadRequest);
}
