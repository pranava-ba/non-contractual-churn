#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <string>
#include <vector>

#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/interval.hpp"
#include "pareto_nbd/worker.hpp"
#include "job_cleanup.hpp"
#include "test_server_fixture.hpp"

// Real HTTP against the shared test server (see test_results_endpoint.cpp for why).

namespace {

drogon::HttpResponsePtr GetSummary(const std::string& job_id) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/jobs/" + job_id + "/summary");
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}

std::string MakeDoneJob(const drogon::orm::DbClientPtr& db,
                        pareto_nbd::test::ScopedJobCleanup& cleanup) {
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) VALUES ($1::uuid, 'done', 'x') "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    return cleanup.Track(rows[0]["id"].as<std::string>());
}

void AddRow(const drogon::orm::DbClientPtr& db, const std::string& job_id, int idx,
            double expected, double p_alive, double clv, double lower, double upper,
            const std::string& quality) {
    auto cust = db->execSqlSync(
        "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "VALUES ($1::uuid, $2, $3::uuid) RETURNING id",
        pareto_nbd::kDefaultBusinessId, "cust-" + job_id + "-" + std::to_string(idx), job_id);
    db->execSqlSync(
        "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
        "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params, "
        "data_quality) "
        "SELECT $1::uuid, c.id, c.external_customer_id, $3, $4, $5, $6, $7, '{}'::jsonb, $8 "
        "FROM customers c WHERE c.id = $2::uuid",
        job_id, cust[0]["id"].as<std::string>(), expected, p_alive, clv, lower, upper, quality);
}

}  // namespace

TEST_CASE("GET /jobs/{id}/summary aggregates a done job, excluding placeholder rows",
          "[api][summary]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = MakeDoneJob(db, cleanup);
    //             idx  exp   p_alive clv   lo    hi    quality
    AddRow(db, job_id, 0, 1.0, 0.55,  10.0, 8.0,  12.0, "ok");
    AddRow(db, job_id, 1, 3.0, 1.0,   30.0, 30.0, 30.0, "ok");
    AddRow(db, job_id, 2, 0.5, 0.25,  0.0,  0.0,  0.0,  "insufficient_history");
    AddRow(db, job_id, 3, 0.0, 0.0,   0.0,  0.0,  0.0,  "forecast_unavailable");

    auto response = GetSummary(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    auto body = nlohmann::json::parse(response->getBody());

    REQUIRE(body["job_id"] == job_id);
    REQUIRE(body["n_customers"] == 4);
    REQUIRE(body["quality_counts"]["ok"] == 2);
    REQUIRE(body["quality_counts"]["insufficient_history"] == 1);
    REQUIRE(body["quality_counts"]["forecast_unavailable"] == 1);
    REQUIRE_FALSE(body["quality_counts"].contains("clv_unavailable"));

    // Valid-forecast rows are the first three: mean p_alive = (0.55 + 1.0 + 0.25) / 3.
    REQUIRE(body["mean_p_alive"].get<double>() == Catch::Approx(0.6));
    REQUIRE(body["total_expected_purchases"].get<double>() == Catch::Approx(4.5));
    // CLV only counts 'ok' rows.
    REQUIRE(body["total_clv"].get<double>() == Catch::Approx(40.0));
    REQUIRE(body["has_clv_interval"] == true);  // row 0 has lower 8 < upper 12

    // p_alive: 10 bins over [0,1]. 0.25 -> bin 3, 0.55 -> bin 6, 1.0 -> clamped into bin 10.
    const auto& pa = body["histograms"]["p_alive"];
    REQUIRE(pa["edges"].size() == 11);
    REQUIRE(pa["counts"].size() == 10);
    REQUIRE(pa["edges"][0].get<double>() == Catch::Approx(0.0));
    REQUIRE(pa["edges"][10].get<double>() == Catch::Approx(1.0));
    REQUIRE(pa["counts"][2] == 1);
    REQUIRE(pa["counts"][5] == 1);
    REQUIRE(pa["counts"][9] == 1);

    // expected_purchases: valid rows are 1.0, 3.0, 0.5; 20 bins over [0, 3.0] (width 0.15).
    // 0.5 -> bin 4, 1.0 -> bin 7, 3.0 (== max) -> clamped into bin 20.
    const auto& ep = body["histograms"]["expected_purchases"];
    REQUIRE(ep["counts"].size() == 20);
    REQUIRE(ep["edges"][20].get<double>() == Catch::Approx(3.0));
    REQUIRE(ep["counts"][3] == 1);
    REQUIRE(ep["counts"][6] == 1);
    REQUIRE(ep["counts"][19] == 1);

    // clv_point: only the two 'ok' rows (10, 30); 20 bins over [0, 30] (width 1.5).
    const auto& clv = body["histograms"]["clv_point"];
    REQUIRE(clv["counts"][6] == 1);    // 10 / 1.5 = 6.67 -> bin 7
    REQUIRE(clv["counts"][19] == 1);   // 30 == max -> bin 20
}

TEST_CASE("summary reports has_clv_interval=false when every interval is degenerate",
          "[api][summary]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = MakeDoneJob(db, cleanup);
    AddRow(db, job_id, 0, 1.0, 0.5, 10.0, 10.0, 10.0, "ok");

    auto response = GetSummary(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    REQUIRE(nlohmann::json::parse(response->getBody())["has_clv_interval"] == false);
}

TEST_CASE("summary of a job with no valid-forecast rows has empty-safe histograms",
          "[api][summary]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = MakeDoneJob(db, cleanup);
    AddRow(db, job_id, 0, 0.0, 0.0, 0.0, 0.0, 0.0, "forecast_unavailable");

    auto response = GetSummary(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    auto body = nlohmann::json::parse(response->getBody());
    REQUIRE(body["n_customers"] == 1);
    REQUIRE(body["mean_p_alive"].get<double>() == Catch::Approx(0.0));
    REQUIRE(body["histograms"]["expected_purchases"]["edges"][20].get<double>() ==
            Catch::Approx(1.0));  // max <= 0 falls back to range [0, 1]
    for (const auto& c : body["histograms"]["p_alive"]["counts"]) REQUIRE(c == 0);
}

TEST_CASE("summary returns 404 for unknown/not-done jobs and 400 for a malformed id",
          "[api][summary]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    REQUIRE(GetSummary("00000000-0000-0000-0000-000000000099")->getStatusCode() ==
            drogon::k404NotFound);

    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) VALUES ($1::uuid, 'running', 'x') "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    REQUIRE(GetSummary(cleanup.Track(rows[0]["id"].as<std::string>()))->getStatusCode() ==
            drogon::k404NotFound);

    REQUIRE(GetSummary("not-a-valid-uuid")->getStatusCode() == drogon::k400BadRequest);
}

TEST_CASE("summary of a job without CLV has has_clv=false, null total_clv and null CLV histogram",
          "[api][summary][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = MakeDoneJob(db, cleanup);
    db->execSqlSync("UPDATE jobs SET has_clv = false WHERE id = $1::uuid", job_id);
    // The worker leaves such rows 'ok' with 0.0 CLV placeholders.
    AddRow(db, job_id, 0, 1.0, 0.55, 0.0, 0.0, 0.0, "ok");
    AddRow(db, job_id, 1, 3.0, 0.9, 0.0, 0.0, 0.0, "ok");

    auto response = GetSummary(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    auto body = nlohmann::json::parse(response->getBody());
    REQUIRE(body["has_clv"] == false);
    REQUIRE(body["total_clv"].is_null());
    REQUIRE(body["histograms"]["clv_point"].is_null());
    // Everything else is unchanged.
    REQUIRE(body["quality_counts"]["ok"] == 2);
    REQUIRE(body["total_expected_purchases"].get<double>() == Catch::Approx(4.0));
    REQUIRE(body["histograms"]["p_alive"]["counts"].size() == 10);
}

TEST_CASE("summary of a CLV job keeps its field names and adds has_clv=true", "[api][summary][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = MakeDoneJob(db, cleanup);
    db->execSqlSync("UPDATE jobs SET has_clv = true WHERE id = $1::uuid", job_id);
    AddRow(db, job_id, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    auto body = nlohmann::json::parse(GetSummary(job_id)->getBody());
    REQUIRE(body["has_clv"] == true);
    REQUIRE(body["total_clv"].get<double>() == Catch::Approx(10.0));
    REQUIRE(body["histograms"]["clv_point"]["counts"].size() == 20);
}

TEST_CASE("summary of a legacy job (has_clv NULL) treats CLV as present iff an ok row exists",
          "[api][summary][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string with_ok = MakeDoneJob(db, cleanup);
    AddRow(db, with_ok, 0, 1.0, 0.5, 10.0, 10.0, 10.0, "ok");
    auto b1 = nlohmann::json::parse(GetSummary(with_ok)->getBody());
    REQUIRE(b1["has_clv"] == true);
    REQUIRE(b1["total_clv"].get<double>() == Catch::Approx(10.0));

    std::string without_ok = MakeDoneJob(db, cleanup);
    AddRow(db, without_ok, 0, 0.5, 0.25, 0.0, 0.0, 0.0, "insufficient_history");
    auto b2 = nlohmann::json::parse(GetSummary(without_ok)->getBody());
    REQUIRE(b2["has_clv"] == false);
    REQUIRE(b2["total_clv"].is_null());
    REQUIRE(b2["histograms"]["clv_point"].is_null());
}

TEST_CASE("summary forecast statistics include clv_unavailable rows (their forecast is real)",
          "[api][summary][m7]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = MakeDoneJob(db, cleanup);
    db->execSqlSync("UPDATE jobs SET has_clv = true WHERE id = $1::uuid", job_id);
    AddRow(db, job_id, 0, 1.0, 0.8, 10.0, 10.0, 10.0, "ok");
    AddRow(db, job_id, 1, 2.0, 0.4, 0.0, 0.0, 0.0, "clv_unavailable");
    AddRow(db, job_id, 2, 0.0, 0.0, 0.0, 0.0, 0.0, "forecast_unavailable");
    auto body = nlohmann::json::parse(GetSummary(job_id)->getBody());
    REQUIRE(body["mean_p_alive"].get<double>() == Catch::Approx(0.6));
    REQUIRE(body["total_expected_purchases"].get<double>() == Catch::Approx(3.0));
    REQUIRE(body["total_clv"].get<double>() == Catch::Approx(10.0));
}

TEST_CASE("summary never reports a CLV interval for a job without CLV", "[api][summary][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    // Inconsistent stored rows (a widened range) on a job whose has_clv is false: the summary
    // must stay self-consistent and report no CLV interval either.
    std::string job_id = MakeDoneJob(db, cleanup);
    db->execSqlSync("UPDATE jobs SET has_clv = false WHERE id = $1::uuid", job_id);
    AddRow(db, job_id, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    auto body = nlohmann::json::parse(GetSummary(job_id)->getBody());
    REQUIRE(body["has_clv"] == false);
    REQUIRE(body["has_clv_interval"] == false);

    // The same rows on a CLV job do report the interval.
    std::string with_clv = MakeDoneJob(db, cleanup);
    db->execSqlSync("UPDATE jobs SET has_clv = true WHERE id = $1::uuid", with_clv);
    AddRow(db, with_clv, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    REQUIRE(nlohmann::json::parse(GetSummary(with_clv)->getBody())["has_clv_interval"] == true);
}

// ---- PIT calibration diagnostic ----

TEST_CASE("PitSummaryResponse adds calibrated = ks <= ks_critical_5pct", "[api][summary][pit]") {
    // Point mass at 0.5, n = 200: far from uniform.
    pareto_nbd::PitSummary mass = pareto_nbd::SummarizePits(std::vector<double>(200, 0.5));
    auto m = pareto_nbd::PitSummaryResponse(nlohmann::json::parse(pareto_nbd::PitSummaryJson(mass)));
    REQUIRE(m["calibrated"] == false);
    REQUIRE(m["n"] == 200);
    REQUIRE(m["bins"][5] == 200);
    REQUIRE(m["ks"].get<double>() == mass.ks);
    REQUIRE(m["ks_critical_5pct"].get<double>() == 1.36 / std::sqrt(200.0));
    REQUIRE(m.size() == 5);

    std::vector<double> grid(400);
    for (size_t i = 0; i < grid.size(); ++i) grid[i] = (static_cast<double>(i) + 0.5) / 400.0;
    pareto_nbd::PitSummary flat = pareto_nbd::SummarizePits(grid);
    REQUIRE(pareto_nbd::PitSummaryResponse(
                nlohmann::json::parse(pareto_nbd::PitSummaryJson(flat)))["calibrated"] == true);

    // Boundary: equality counts as calibrated.
    nlohmann::json eq{{"bins", {0, 0, 0, 0, 0, 0, 0, 0, 0, 100}}, {"n", 100}, {"ks", 0.136},
                      {"ks_critical_5pct", 0.136}};
    REQUIRE(pareto_nbd::PitSummaryResponse(eq)["calibrated"] == true);
}

TEST_CASE("PitSummaryResponse is null for a stored value of the wrong shape", "[api][summary][pit]") {
    const nlohmann::json good{{"bins", {1, 1, 1, 1, 1, 1, 1, 1, 1, 1}}, {"n", 10}, {"ks", 0.05},
                              {"ks_critical_5pct", 0.43}};
    REQUIRE(pareto_nbd::PitSummaryResponse(good).is_object());
    auto with = [&](const char* key, nlohmann::json v) {
        nlohmann::json j = good;
        j[key] = std::move(v);
        return j;
    };
    auto without = [&](const char* key) {
        nlohmann::json j = good;
        j.erase(key);
        return j;
    };
    const std::vector<nlohmann::json> bad{
        nlohmann::json(nullptr), nlohmann::json::array(), nlohmann::json("x"), nlohmann::json(3),
        without("bins"), without("n"), without("ks"), without("ks_critical_5pct"),
        with("bins", nlohmann::json::array()),                            // 0 bins
        with("bins", {1, 1, 1, 1, 1, 1, 1, 1, 1}),                        // 9 bins
        with("bins", {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}),                  // 11 bins
        with("bins", {1, 1, 1, 1, 1, 1, 1, 1, 1, 1.5}),                   // non-integer
        with("bins", {1, 1, 1, 1, 1, 1, 1, 1, 1, "1"}),                   // string
        with("bins", {1, 1, 1, 1, 1, 1, 1, 1, 1, -1}),                    // negative
        with("bins", "1,1,1,1,1,1,1,1,1,1"),
        with("n", -1), with("n", 10.5), with("n", "10"), with("n", nullptr),
        with("ks", "0.05"), with("ks", nullptr), with("ks_critical_5pct", "x"),
    };
    for (const auto& j : bad) {
        INFO(j.dump());
        nlohmann::json r;
        REQUIRE_NOTHROW(r = pareto_nbd::PitSummaryResponse(j));
        REQUIRE(r.is_null());
    }
}

TEST_CASE("summary reports pit: null for a malformed stored PIT summary", "[api][summary][pit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    for (const char* stored : {R"({"bins":[1,2,3],"n":6,"ks":0.1,"ks_critical_5pct":0.5})",
                               R"({"bins":[1,1,1,1,1,1,1,1,1,1],"n":"ten","ks":0.1,"ks_critical_5pct":0.5})",
                               R"([1,2,3])", R"("text")"}) {
        INFO(stored);
        std::string job_id = MakeDoneJob(db, cleanup);
        db->execSqlSync("UPDATE jobs SET pit_summary = $2::jsonb WHERE id = $1::uuid", job_id,
                        std::string(stored));
        AddRow(db, job_id, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
        auto response = GetSummary(job_id);
        REQUIRE(response->getStatusCode() == drogon::k200OK);
        auto body = nlohmann::json::parse(response->getBody());
        REQUIRE(body.contains("pit"));
        REQUIRE(body["pit"].is_null());
        REQUIRE(body["n_customers"] == 1);
    }
}

TEST_CASE("summary serves the stored PIT summary, or null when there is none",
          "[api][summary][pit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    // A done job with a stored summary: the exact object, with calibrated derived from it.
    std::string with_pit = MakeDoneJob(db, cleanup);
    db->execSqlSync(
        "UPDATE jobs SET pit_summary = $2::jsonb WHERE id = $1::uuid", with_pit,
        std::string(R"({"bins":[30,25,20,20,20,20,20,20,15,10],"n":200,)"
                    R"("ks":0.125,"ks_critical_5pct":0.09616652224137046})"));
    AddRow(db, with_pit, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    auto b1 = nlohmann::json::parse(GetSummary(with_pit)->getBody());
    const nlohmann::json expected{{"bins", {30, 25, 20, 20, 20, 20, 20, 20, 15, 10}},
                                  {"n", 200},
                                  {"ks", 0.125},
                                  {"ks_critical_5pct", 0.09616652224137046},
                                  {"calibrated", false}};
    REQUIRE(b1["pit"] == expected);
    // Additive: the existing fields are all still there.
    REQUIRE(b1["has_clv_interval"] == true);
    REQUIRE(b1["n_customers"] == 1);

    // A calibrated one.
    std::string ok_pit = MakeDoneJob(db, cleanup);
    db->execSqlSync(
        "UPDATE jobs SET pit_summary = $2::jsonb WHERE id = $1::uuid", ok_pit,
        std::string(R"({"bins":[20,20,20,20,20,20,20,20,20,20],"n":200,)"
                    R"("ks":0.01,"ks_critical_5pct":0.09616652224137046})"));
    REQUIRE(nlohmann::json::parse(GetSummary(ok_pit)->getBody())["pit"]["calibrated"] == true);

    // A done job without one (backtest did not run, or a legacy row): null, not zeros.
    std::string without = MakeDoneJob(db, cleanup);
    AddRow(db, without, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    auto b2 = nlohmann::json::parse(GetSummary(without)->getBody());
    REQUIRE(b2.contains("pit"));
    REQUIRE(b2["pit"].is_null());

    // Not done: still a 404, whatever is stored.
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, pit_summary) "
        "VALUES ($1::uuid, 'failed', 'x', '{\"bins\":[],\"n\":0,\"ks\":0,\"ks_critical_5pct\":0}') "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    REQUIRE(GetSummary(cleanup.Track(rows[0]["id"].as<std::string>()))->getStatusCode() ==
            drogon::k404NotFound);
}

// ---- MCMC posterior summary ----

TEST_CASE("summary serves the stored posterior summary as params, or null", "[api][summary][params]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    const std::string stored =
        R"({"r":{"mean":0.7,"sd":0.07,"lo":0.56,"hi":0.84},"alpha":{"mean":11,"sd":1.1,"lo":8.8,"hi":13.2},)"
        R"("s":{"mean":0.6,"sd":0.06,"lo":0.48,"hi":0.72},"beta":{"mean":13,"sd":1.3,"lo":10.4,"hi":15.6}})";
    std::string with_params = MakeDoneJob(db, cleanup);
    db->execSqlSync("UPDATE jobs SET param_summary = $2::jsonb WHERE id = $1::uuid", with_params, stored);
    AddRow(db, with_params, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    auto b1 = nlohmann::json::parse(GetSummary(with_params)->getBody());
    REQUIRE(b1["params"] == nlohmann::json::parse(stored));
    REQUIRE(b1["n_customers"] == 1);  // additive: the other fields are still there

    // Amortized fit (nothing stored): null, not an empty object.
    std::string without = MakeDoneJob(db, cleanup);
    AddRow(db, without, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
    auto b2 = nlohmann::json::parse(GetSummary(without)->getBody());
    REQUIRE(b2.contains("params"));
    REQUIRE(b2["params"].is_null());

    // A stored value of the wrong shape is reported as null rather than failing the page.
    for (const char* bad : {R"({"r":{"mean":1}})", R"([1,2])", R"("text")",
                            R"({"r":{"mean":-1,"sd":0,"lo":1,"hi":2},"alpha":{"mean":1,"sd":0,"lo":1,"hi":2},)"
                            R"("s":{"mean":1,"sd":0,"lo":1,"hi":2},"beta":{"mean":1,"sd":0,"lo":1,"hi":2}})"}) {
        INFO(bad);
        std::string job_id = MakeDoneJob(db, cleanup);
        db->execSqlSync("UPDATE jobs SET param_summary = $2::jsonb WHERE id = $1::uuid", job_id,
                        std::string(bad));
        AddRow(db, job_id, 0, 1.0, 0.55, 10.0, 8.0, 12.0, "ok");
        auto response = GetSummary(job_id);
        REQUIRE(response->getStatusCode() == drogon::k200OK);
        REQUIRE(nlohmann::json::parse(response->getBody())["params"].is_null());
    }
}

namespace {
// Eight ok rows worth 10..80 (top quarter: 70 and 80) plus a low-history row that must never count.
std::string MakeSlippingJob(const drogon::orm::DbClientPtr& db,
                            pareto_nbd::test::ScopedJobCleanup& cleanup) {
    const std::string job_id = MakeDoneJob(db, cleanup);
    for (int i = 1; i <= 8; ++i) {
        const double clv = 10.0 * i;
        const double p_alive = (i == 7 || i == 1) ? 0.2 : (i == 8 ? 0.5 : 0.9);
        AddRow(db, job_id, i, 1.0, p_alive, clv, clv, clv, "ok");
    }
    AddRow(db, job_id, 9, 1.0, 0.1, 999.0, 999.0, 999.0, "insufficient_history");
    return job_id;
}
}  // namespace

TEST_CASE("slipping away is top-quarter value with P(alive) below a half, in summary and results",
          "[api][summary][slipping]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string job_id = MakeSlippingJob(db, cleanup);

    auto body = nlohmann::json::parse(GetSummary(job_id)->getBody());
    REQUIRE(body["slipping"]["count"] == 1);
    REQUIRE(body["slipping"]["total_clv"].get<double>() == Catch::Approx(70.0));

    auto results = [&](const std::string& segment) {
        auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setPath("/jobs/" + job_id + "/results");
        req->setParameter("segment", segment);
        auto [result, response] = client->sendRequest(req, 5.0);
        REQUIRE(result == drogon::ReqResult::Ok);
        return response;
    };
    auto page = nlohmann::json::parse(results("slipping")->getBody());
    REQUIRE(page["total"] == 1);
    REQUIRE(page["customers"].size() == 1);
    REQUIRE(page["customers"][0]["clv_point"].get<double>() == Catch::Approx(70.0));
    REQUIRE(results("x")->getStatusCode() == drogon::k400BadRequest);

    db->execSqlSync("UPDATE jobs SET has_clv = false WHERE id = $1::uuid", job_id);
    REQUIRE(nlohmann::json::parse(GetSummary(job_id)->getBody())["slipping"].is_null());
    REQUIRE(nlohmann::json::parse(results("slipping")->getBody())["total"] == 0);
}
