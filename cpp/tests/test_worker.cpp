#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <drogon/utils/Utilities.h>
#include <nlohmann/json.hpp>
#include <string_view>

#include "pareto_nbd/clv.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/interval.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "pareto_nbd/worker.hpp"
#include "job_cleanup.hpp"

TEST_CASE("ProcessOneJob ingests, forecasts, and writes results for a queued job", "[worker]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    std::string key = "uploads/test-job.csv";
    storage.Put(key, "customer_id,transaction_date,amount\n"
                      "A,2024-01-01,10.0\nA,2024-01-08,5.0\nA,2024-01-22,8.0\n"
                      "B,2024-01-01,3.0\n"
                      "C,2024-01-15,20.0\nC,2024-01-29,6.0\n");

    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', $2) RETURNING id",
        pareto_nbd::kDefaultBusinessId, key);
    std::string job_id = cleanup.Track(rows[0]["id"].as<std::string>());

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto job_rows = db->execSqlSync("SELECT status, error_reason FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(job_rows[0]["status"].as<std::string>() == "done");
    REQUIRE(job_rows[0]["error_reason"].isNull());

    auto result_rows = db->execSqlSync(
        "SELECT fr.expected_purchases, fr.p_alive, fr.clv_point, c.external_customer_id "
        "FROM forecast_results fr JOIN customers c ON c.id = fr.customer_id "
        "WHERE fr.job_id = $1::uuid ORDER BY c.external_customer_id", job_id);
    REQUIRE(result_rows.size() == 3);  // A, B, C
    for (const auto& row : result_rows) {
        REQUIRE(row["expected_purchases"].as<double>() >= 0.0);
        double p_alive = row["p_alive"].as<double>();
        REQUIRE(p_alive >= 0.0);
        REQUIRE(p_alive <= 1.0);
    }
}

TEST_CASE("ProcessOneJob marks a job failed (not a crash) on a malformed CSV", "[worker]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    std::string key = "uploads/test-job-bad.csv";
    storage.Put(key, "customer_id,amount\nA,10.0\n");  // missing transaction_date

    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', $2) RETURNING id",
        pareto_nbd::kDefaultBusinessId, key);
    std::string job_id = cleanup.Track(rows[0]["id"].as<std::string>());

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto job_rows = db->execSqlSync("SELECT status, error_reason FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(job_rows[0]["status"].as<std::string>() == "failed");
    REQUIRE_FALSE(job_rows[0]["error_reason"].isNull());
}

TEST_CASE("ScoreCohortAndWriteResults skips an overflow-triggering customer without failing "
          "the rest of the cohort",
          "[worker]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    // Exact (r, alpha, s, beta) from models/forecast_golden.json's known
    // "C++ limitation: alpha/beta=1e-8, x=0 -> ForecastOverflowError" case: alpha/beta is
    // extreme enough that an x=0, t_x=0 customer overflows the fast series path. The worker
    // doesn't get to pick AmortizedModel's predicted (r, alpha, s, beta) for a crafted CSV,
    // so this test calls ScoreCohortAndWriteResults directly with this cohort-level
    // (population) parameter set, exactly as ProcessOneJob would after AmortizedModel::predict
    // happened to return it.
    const pareto_nbd::ParetoNbdParams overflow_params{0.7, 1e-6, 0.6, 100.0};

    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', 'uploads/unused.csv') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    std::string job_id = cleanup.Track(rows[0]["id"].as<std::string>());

    pareto_nbd::CustomerFeatures cohort;
    cohort.has_monetary = false;
    // "Overflow": x=0, t_x=0 -- the exact golden-case combination that throws
    // ForecastOverflowError for overflow_params.
    cohort.customer_id = {"overflow-cust", "normal-cust-1", "normal-cust-2"};
    cohort.x = {0.0, 5.0, 2.0};
    cohort.t_x = {0.0, 25.0, 29.0};
    cohort.T_cal = {30.0, 30.0, 30.0};

    // Sanity-check the test's own premise before exercising the worker code: at t_x=0 this
    // params/x=0 combination really does overflow, and the other two customers' (t_x, T)
    // combinations really do not (same params, just far from the t_x=0 edge case).
    REQUIRE(pareto_nbd::WouldOverflow(overflow_params, 0.0));
    REQUIRE_THROWS_AS(pareto_nbd::p_alive(overflow_params, 0.0, 0.0, 30.0),
                      pareto_nbd::ForecastOverflowError);
    REQUIRE_NOTHROW(pareto_nbd::p_alive(overflow_params, 5.0, 25.0, 30.0));
    REQUIRE_NOTHROW(pareto_nbd::p_alive(overflow_params, 2.0, 29.0, 30.0));

    pareto_nbd::ScoreCohortAndWriteResults(job_id, db, cohort, overflow_params);

    auto result_rows = db->execSqlSync(
        "SELECT c.external_customer_id, fr.expected_purchases, fr.p_alive, fr.data_quality "
        "FROM forecast_results fr JOIN customers c ON c.id = fr.customer_id "
        "WHERE fr.job_id = $1::uuid ORDER BY c.external_customer_id", job_id);

    // Every customer in the cohort gets exactly one row now (Task 10): the overflow
    // customer is no longer silently omitted, it gets a 'forecast_unavailable' row with
    // placeholder 0.0 figures, while the two non-overflowing customers score normally.
    REQUIRE(result_rows.size() == 3);
    for (const auto& row : result_rows) {
        std::string ext_id = row["external_customer_id"].as<std::string>();
        if (ext_id == "overflow-cust") {
            REQUIRE(row["data_quality"].as<std::string>() == "forecast_unavailable");
            REQUIRE(row["expected_purchases"].as<double>() == 0.0);
            REQUIRE(row["p_alive"].as<double>() == 0.0);
        } else {
            REQUIRE(row["data_quality"].as<std::string>() == "ok");
            REQUIRE(row["p_alive"].as<double>() >= 0.0);
            REQUIRE(row["p_alive"].as<double>() <= 1.0);
        }
    }

    // The customer row itself is still created for the overflow customer too.
    auto cust_rows = db->execSqlSync(
        "SELECT external_customer_id FROM customers WHERE business_id = $1::uuid "
        "AND external_customer_id = 'overflow-cust'",
        pareto_nbd::kDefaultBusinessId);
    REQUIRE(cust_rows.size() == 1);
}

TEST_CASE("ProcessOneJob flags single-transaction customers as insufficient_history", "[worker]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads2");
    storage.Put("uploads/thin.csv",
                "customer_id,transaction_date,amount\n"
                "A,2024-01-01,10.0\nA,2024-01-08,5.0\n"  // A has repeats: sufficient
                "B,2024-01-01,3.0\n");                    // B: single transaction, x=0

    auto job_rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) VALUES ($1::uuid, 'queued', 'uploads/thin.csv') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    std::string job_id = cleanup.Track(job_rows[0]["id"].as<std::string>());

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto rows = db->execSqlSync(
        "SELECT c.external_customer_id, fr.data_quality "
        "FROM forecast_results fr JOIN customers c ON c.id = fr.customer_id "
        "WHERE fr.job_id = $1::uuid ORDER BY c.external_customer_id", job_id);
    REQUIRE(rows.size() == 2);
    REQUIRE(rows[0]["external_customer_id"].as<std::string>() == "A");
    REQUIRE(rows[0]["data_quality"].as<std::string>() == "ok");
    REQUIRE(rows[1]["external_customer_id"].as<std::string>() == "B");
    REQUIRE(rows[1]["data_quality"].as<std::string>() == "insufficient_history");
}

TEST_CASE("ScoreCohortAndWriteResults never writes a NaN CLV: a degenerate Gamma-Gamma fit "
          "flags 'clv_unavailable' with 0.0 placeholders",
          "[worker][clv]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    // 20 single-repeat (x=1) customers whose mean spends span ~7 orders of magnitude (the
    // 2.5%..97.5% quantiles of the Gamma-Gamma marginal for p=0.3, q=0.4), plus one x=4
    // customer and one x=0 customer. Spend this dispersed drives fit_gamma_gamma to p+q < 1
    // (verified below), so posterior_mean_nu's Inverse-Gamma shape p*x+q is <= 1 -- i.e. NaN
    // -- for every x=1 customer (and q <= 1 makes it NaN for the x=0 one too), while the x=4
    // customer's shape 4p+q > 1 keeps a finite CLV.
    const std::vector<double> spends = {0.01,   0.07,   0.41,   1.26,    2.93,    5.8,      10.36,
                                        17.26,  27.44,  42.35,  64.28,   97.14,   147.96,   230.37,
                                        373.45, 647.51, 1256.0, 2977.7, 10806.83, 169190.2};
    pareto_nbd::CustomerFeatures cohort;
    cohort.has_monetary = true;
    for (size_t i = 0; i < spends.size(); ++i) {
        cohort.customer_id.push_back("nan-clv-x1-" + std::to_string(i));
        cohort.x.push_back(1.0);
        cohort.t_x.push_back(10.0);
        cohort.T_cal.push_back(30.0);
        cohort.m_bar.push_back(spends[i]);
    }
    cohort.customer_id.push_back("nan-clv-x4");
    cohort.x.push_back(4.0);
    cohort.t_x.push_back(25.0);
    cohort.T_cal.push_back(30.0);
    cohort.m_bar.push_back(50.0);
    cohort.customer_id.push_back("nan-clv-x0");
    cohort.x.push_back(0.0);
    cohort.t_x.push_back(0.0);
    cohort.T_cal.push_back(30.0);
    cohort.m_bar.push_back(0.0);

    // Premise checks -- on the real C++ fit, not an assumption carried over from Python.
    const auto gg = pareto_nbd::fit_gamma_gamma(cohort.x, cohort.m_bar);
    INFO("fitted p=" << gg.p << " q=" << gg.q << " v=" << gg.v);
    REQUIRE(gg.p + gg.q <= 1.0);
    REQUIRE(gg.q <= 1.0);
    REQUIRE(4.0 * gg.p + gg.q > 1.0);
    const auto nu = pareto_nbd::posterior_mean_nu(cohort.x, cohort.m_bar, gg);
    REQUIRE(std::isnan(nu[0]));
    REQUIRE(std::isfinite(nu[spends.size()]));  // the x=4 customer

    // Ordinary, non-overflowing population parameters so every customer scores (the CLV
    // path is what's under test here, not the forecast path).
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};
    REQUIRE_FALSE(pareto_nbd::WouldOverflow(params, 0.0));

    // These fixed external ids are upserted by the worker (ON CONFLICT DO UPDATE on
    // customers), and forecast_results rows are keyed by this run's fresh job_id, so reruns
    // never collide.
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', 'uploads/unused.csv') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    std::string job_id = cleanup.Track(rows[0]["id"].as<std::string>());

    pareto_nbd::ScoreCohortAndWriteResults(job_id, db, cohort, params);

    auto result_rows = db->execSqlSync(
        "SELECT c.external_customer_id, fr.clv_point, fr.clv_lower, fr.clv_upper, "
        "fr.p_alive, fr.data_quality, "
        "(fr.clv_point = 'NaN'::float8 OR fr.clv_lower = 'NaN'::float8 OR "
        " fr.clv_upper = 'NaN'::float8) AS has_nan "
        "FROM forecast_results fr JOIN customers c ON c.id = fr.customer_id "
        "WHERE fr.job_id = $1::uuid",
        job_id);
    REQUIRE(result_rows.size() == spends.size() + 2);

    size_t clv_unavailable = 0;
    for (const auto& row : result_rows) {
        const std::string ext_id = row["external_customer_id"].as<std::string>();
        const std::string dq = row["data_quality"].as<std::string>();
        INFO("customer " << ext_id << " data_quality=" << dq);
        // No NaN reached the database for anyone (checked on the Postgres side too).
        REQUIRE_FALSE(row["has_nan"].as<bool>());
        REQUIRE(std::isfinite(row["clv_point"].as<double>()));
        REQUIRE(std::isfinite(row["clv_lower"].as<double>()));
        REQUIRE(std::isfinite(row["clv_upper"].as<double>()));

        if (ext_id == "nan-clv-x4") {
            // Finite posterior mean: a real CLV, normal 'ok' row.
            REQUIRE(dq == "ok");
            REQUIRE(row["clv_point"].as<double>() > 0.0);
        } else if (ext_id == "nan-clv-x0") {
            // Also NaN (q <= 1), but 'insufficient_history' is the more specific reason and
            // is kept -- never overwritten by 'clv_unavailable'.
            REQUIRE(dq == "insufficient_history");
            REQUIRE(row["clv_point"].as<double>() == 0.0);
        } else {
            // Would have been 'ok' (x>0, scored): flagged, with 0.0 placeholders, while the
            // forecast itself (p_alive) is still a real figure.
            REQUIRE(dq == "clv_unavailable");
            REQUIRE(row["clv_point"].as<double>() == 0.0);
            REQUIRE(row["clv_lower"].as<double>() == 0.0);
            REQUIRE(row["clv_upper"].as<double>() == 0.0);
            REQUIRE(row["p_alive"].as<double>() > 0.0);
            ++clv_unavailable;
        }
    }
    REQUIRE(clv_unavailable == spends.size());
}

TEST_CASE("ProcessOneJob does not throw for a malformed (non-UUID) job id", "[worker]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    // The exact input the final review pushed onto the real queue: previously the very first
    // statement (UPDATE ... WHERE id = 'not-a-uuid'::uuid) threw outside any try/catch, and
    // the exception escaped ProcessOneJob and killed the worker process. Now the whole body is
    // guarded, and the best-effort failure marking (which ALSO throws for this id) is
    // swallowed and logged.
    REQUIRE_NOTHROW(pareto_nbd::ProcessOneJob("not-a-uuid", db, storage));
    // A well-formed id that matches no job is a quiet no-op, too.
    REQUIRE_NOTHROW(
        pareto_nbd::ProcessOneJob("00000000-0000-0000-0000-0000000000ff", db, storage));
}

TEST_CASE("ProcessOneJob marks a job failed (not a crash) when its upload file is missing",
          "[worker]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', 'uploads/definitely-does-not-exist.csv') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    std::string job_id = cleanup.Track(rows[0]["id"].as<std::string>());

    REQUIRE_NOTHROW(pareto_nbd::ProcessOneJob(job_id, db, storage));

    auto job_rows =
        db->execSqlSync("SELECT status, error_reason FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(job_rows[0]["status"].as<std::string>() == "failed");
    REQUIRE_FALSE(job_rows[0]["error_reason"].isNull());
}

namespace {
void SetEnvW(const char* k, const std::string& v) {
#ifdef _WIN32
    _putenv_s(k, v.c_str());
#else
    setenv(k, v.c_str(), 1);
#endif
}
std::string InsertJobWithMode(drogon::orm::DbClientPtr db,
                              pareto_nbd::test::ScopedJobCleanup& cleanup, const std::string& key,
                              const std::string& mode) {
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode) "
        "VALUES ($1::uuid, 'queued', $2, $3) RETURNING id",
        pareto_nbd::kDefaultBusinessId, key, mode);
    return cleanup.Track(rows[0]["id"].as<std::string>());
}
const char* kSmallCsv = "customer_id,transaction_date,amount\n"
                         "A,2024-01-01,10.0\nA,2024-01-08,5.0\nA,2024-01-22,8.0\n"
                         "B,2024-01-01,3.0\nC,2024-01-15,20.0\nC,2024-01-29,6.0\n";
}  // namespace

TEST_CASE("fit_mode=mcmc uses the CLI's parameters and records fit_method", "[worker][mcmc]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/mcmc-ok.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/mcmc-ok.csv", "mcmc");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, fit_method, fit_note, mcmc_draws_path FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    if (j[0]["fit_method"].as<std::string>() != "mcmc") { SKIP("python not launchable"); }
    REQUIRE(j[0]["fit_note"].isNull());
    REQUIRE_FALSE(j[0]["mcmc_draws_path"].isNull());
    auto p = db->execSqlSync(
        "SELECT model_params->>'r' AS r FROM forecast_results WHERE job_id=$1::uuid LIMIT 1", job_id);
    REQUIRE(std::stod(p[0]["r"].as<std::string>()) == 0.7);
    // The sampler's posterior summary is stored with the done flip.
    auto ps = db->execSqlSync(
        "SELECT param_summary->'beta'->>'mean' AS m, param_summary->'r'->>'lo' AS lo "
        "FROM jobs WHERE id=$1::uuid",
        job_id);
    REQUIRE_FALSE(ps[0]["m"].isNull());
    REQUIRE(std::stod(ps[0]["m"].as<std::string>()) == 13.0);
    REQUIRE(std::stod(ps[0]["lo"].as<std::string>()) == 0.7 * 0.8);
}

TEST_CASE("fit_mode=mcmc falls back to the amortized fit with a note when the CLI fails",
          "[worker][mcmc]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/does_not_exist.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/mcmc-fail.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/mcmc-fail.csv", "mcmc");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync("SELECT status, fit_method, fit_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["fit_method"].as<std::string>() == "amortized");
    REQUIRE(j[0]["fit_note"].as<std::string>().rfind("High-precision refit unavailable", 0) == 0);
}

TEST_CASE("auto on a tiny cohort stays on the fast path without spawning Python",
          "[worker][mcmc]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // A CLI path that would fail loudly if it were ever invoked.
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/does_not_exist.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/auto-tiny.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/auto-tiny.csv", "auto");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync("SELECT fit_method, fit_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["fit_method"].as<std::string>() == "amortized");
    REQUIRE(j[0]["fit_note"].isNull());
}

namespace {
std::string InsertJobWithIntervalMode(drogon::orm::DbClientPtr db,
                                      pareto_nbd::test::ScopedJobCleanup& cleanup,
                                      const std::string& key, const std::string& interval_mode) {
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode, interval_mode) "
        "VALUES ($1::uuid, 'queued', $2, 'fast', $3) RETURNING id",
        pareto_nbd::kDefaultBusinessId, key, interval_mode);
    return cleanup.Track(rows[0]["id"].as<std::string>());
}
}  // namespace

TEST_CASE("interval_mode=auto on a short upload records a parametric fallback with a note",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-auto.csv", kSmallCsv);
    std::string job_id = InsertJobWithIntervalMode(db, cleanup, "uploads/interval-auto.csv", "auto");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].as<std::string>() == "parametric");
    REQUIRE_FALSE(j[0]["interval_note"].isNull());
    auto r = db->execSqlSync(
        "SELECT count(*) FILTER (WHERE clv_upper > clv_lower) AS wide, "
        "count(*) FILTER (WHERE clv_lower > clv_point OR clv_upper < clv_point) AS bad "
        "FROM forecast_results WHERE job_id=$1::uuid", job_id);
    REQUIRE(r[0]["wide"].as<long>() > 0);
    REQUIRE(r[0]["bad"].as<long>() == 0);  // the point estimate always sits inside its range
}

TEST_CASE("interval_mode=none keeps lower == upper == point and records no method",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-none.csv", kSmallCsv);
    std::string job_id = InsertJobWithIntervalMode(db, cleanup, "uploads/interval-none.csv", "none");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].isNull());
    REQUIRE(j[0]["interval_note"].isNull());
    auto r = db->execSqlSync(
        "SELECT count(*) FILTER (WHERE clv_upper <> clv_lower OR clv_lower <> clv_point) AS moved "
        "FROM forecast_results WHERE job_id=$1::uuid", job_id);
    REQUIRE(r[0]["moved"].as<long>() == 0);
}

TEST_CASE("an upload without an amount column gets no interval method (no CLV to range)",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-noamount.csv",
                "customer_id,transaction_date\n"
                "A,2024-01-01\nA,2024-01-08\nA,2024-01-22\nB,2024-01-01\nC,2024-01-15\nC,2024-01-29\n");
    std::string job_id = InsertJobWithIntervalMode(db, cleanup, "uploads/interval-noamount.csv", "auto");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].isNull());
    REQUIRE(j[0]["interval_note"].isNull());
}

namespace {
std::string JobStatus(drogon::orm::DbClientPtr db, const std::string& job_id) {
    auto r = db->execSqlSync("SELECT status FROM jobs WHERE id=$1::uuid", job_id);
    return r[0]["status"].as<std::string>();
}
// Polls until the job's status equals `want` or `timeout` elapses; returns whether it did.
bool WaitForStatus(drogon::orm::DbClientPtr db, const std::string& job_id, const std::string& want,
                   std::chrono::milliseconds timeout) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (JobStatus(db, job_id) == want) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return JobStatus(db, job_id) == want;
}
}  // namespace

TEST_CASE("RunWorkerLoop processes a queued job and exits on stop", "[worker][lanes]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/loop-basic.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/loop-basic.csv", "fast");
    REQUIRE(pareto_nbd::EnqueueJob(redis, job_id, pareto_nbd::kTestJobQueueKey));

    std::atomic<bool> stop{false};
    std::thread t([&] {
        pareto_nbd::RunWorkerLoop(redis, db, storage, pareto_nbd::kTestJobQueueKey, stop, 1);
    });
    bool done = WaitForStatus(db, job_id, "done", std::chrono::seconds(20));
    stop = true;
    t.join();
    REQUIRE(done);
}

TEST_CASE("a busy slow-lane job does not block the fast lane", "[worker][lanes]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString, 4);
    auto redis_fast = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    auto redis_slow = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis_fast || !redis_slow) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // The fake CLI sleeps 10 s, so the slow lane is provably occupied for that long.
    SetEnvW("PARETO_MCMC_CLI",
            std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/lane_sleepy_mcmc_cli.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/lane-slow.csv", kSmallCsv);
    storage.Put("uploads/lane-fast.csv", kSmallCsv);
    std::string slow_id = InsertJobWithMode(db, cleanup, "uploads/lane-slow.csv", "mcmc");
    std::string fast_id = InsertJobWithMode(db, cleanup, "uploads/lane-fast.csv", "fast");

    // A separate client for the test's own enqueues: the loop threads block in BLPOP on
    // redis_slow / redis_fast, and a Redis client must not be shared between threads.
    auto redis_enq = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis_enq) { SKIP("Redis not reachable"); }
    // Drain stale ids (other tests, aborted runs) so they can't eat into the timing budget.
    auto drain_queues = [&] {
        for (const std::string& q : {pareto_nbd::kTestJobQueueKey, pareto_nbd::kTestSlowJobQueueKey}) {
            while (pareto_nbd::DequeueJob(redis_enq, 1, q)) {}
        }
    };
    drain_queues();

    std::atomic<bool> stop{false};
    std::thread slow_loop([&] {
        pareto_nbd::RunWorkerLoop(redis_slow, db, storage, pareto_nbd::kTestSlowJobQueueKey, stop, 1);
    });
    std::thread fast_loop([&] {
        pareto_nbd::RunWorkerLoop(redis_fast, db, storage, pareto_nbd::kTestJobQueueKey, stop, 1);
    });

    auto enq = pareto_nbd::EnqueueJob(redis_enq, slow_id, pareto_nbd::kTestSlowJobQueueKey);
    // Only enqueue the fast job once the slow lane is demonstrably busy with the MCMC job.
    bool slow_running = enq && WaitForStatus(db, slow_id, "running", std::chrono::seconds(20));
    bool enq_fast = slow_running &&
                    pareto_nbd::EnqueueJob(redis_enq, fast_id, pareto_nbd::kTestJobQueueKey);
    // The 10 s sleep would force a serial worker to take >10 s here; 8 s is generous for the
    // fast job yet still fails a serial implementation.
    bool fast_done = enq_fast && WaitForStatus(db, fast_id, "done", std::chrono::seconds(8));
    std::string slow_status_when_fast_done = JobStatus(db, slow_id);

    // Cleanup before asserting so a failure never leaves threads or queued ids behind.
    bool slow_done = WaitForStatus(db, slow_id, "done", std::chrono::seconds(60));
    stop = true;
    slow_loop.join();
    fast_loop.join();
    drain_queues();
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");

    REQUIRE(enq);
    REQUIRE(slow_running);
    REQUIRE(enq_fast);
    REQUIRE(fast_done);
    REQUIRE(slow_status_when_fast_done == "running");
    REQUIRE(slow_done);
}

TEST_CASE("a malformed queue entry does not end the worker loop", "[worker][lanes]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/loop-resilient.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/loop-resilient.csv", "fast");
    REQUIRE(pareto_nbd::EnqueueJob(redis, "not-a-uuid", pareto_nbd::kTestJobQueueKey));
    REQUIRE(pareto_nbd::EnqueueJob(redis, job_id, pareto_nbd::kTestJobQueueKey));

    std::atomic<bool> stop{false};
    std::thread t([&] {
        pareto_nbd::RunWorkerLoop(redis, db, storage, pareto_nbd::kTestJobQueueKey, stop, 1);
    });
    bool done = WaitForStatus(db, job_id, "done", std::chrono::seconds(20));
    stop = true;
    t.join();
    REQUIRE(done);
}

// ---------------------------------------------------------------------------------------------
// Hardening Task 2: atomic claim (I1), heartbeat (C1a), transactional batched writes (I8).
// ---------------------------------------------------------------------------------------------

namespace {
// A job row in an arbitrary status with fixed, recognisable completed_at / error_reason values,
// so a test can prove ProcessOneJob did not touch it.
std::string InsertJobInStatus(drogon::orm::DbClientPtr db,
                              pareto_nbd::test::ScopedJobCleanup& cleanup, const std::string& key,
                              const std::string& status) {
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode, error_reason, completed_at) "
        "VALUES ($1::uuid, $2, $3, 'fast', "
        " CASE WHEN $2 = 'failed' THEN 'original reason' END, "
        " CASE WHEN $2 IN ('failed','done') THEN '2020-01-01T00:00:00Z'::timestamptz END) "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId, status, key);
    return cleanup.Track(rows[0]["id"].as<std::string>());
}
struct JobSnapshot {
    std::string status, error_reason, completed_at;
    long results = 0;
};
JobSnapshot Snapshot(drogon::orm::DbClientPtr db, const std::string& job_id) {
    auto r = db->execSqlSync(
        "SELECT status, COALESCE(error_reason, '<null>') AS er, "
        "COALESCE(completed_at::text, '<null>') AS ca, "
        "(SELECT count(*) FROM forecast_results WHERE job_id = $1::uuid) AS n "
        "FROM jobs WHERE id = $1::uuid",
        job_id);
    return {r[0]["status"].as<std::string>(), r[0]["er"].as<std::string>(),
            r[0]["ca"].as<std::string>(), r[0]["n"].as<long>()};
}
// n synthetic customers whose ids start with `prefix`; x cycles 0..4 so a fifth of them are
// x == 0 (insufficient_history). No spend column, so no CLV.
pareto_nbd::CustomerFeatures SyntheticCohort(const std::string& prefix, size_t n) {
    pareto_nbd::CustomerFeatures c;
    c.has_monetary = false;
    for (size_t i = 0; i < n; ++i) {
        double x = static_cast<double>(i % 5);
        c.customer_id.push_back(prefix + std::to_string(i));
        c.x.push_back(x);
        c.t_x.push_back(x == 0.0 ? 0.0 : 5.0 + static_cast<double>(i % 20));
        c.T_cal.push_back(30.0);
    }
    return c;
}
std::string InsertBareJob(drogon::orm::DbClientPtr db, pareto_nbd::test::ScopedJobCleanup& cleanup,
                          const std::string& status = "queued") {
    return cleanup.Track(db->execSqlSync(
                             "INSERT INTO jobs (business_id, status, upload_path) "
                             "VALUES ($1::uuid, $2, 'uploads/unused.csv') RETURNING id",
                             pareto_nbd::kDefaultBusinessId, status)[0]["id"]
                             .as<std::string>());
}
}  // namespace

TEST_CASE("ProcessOneJob leaves a job that is not 'queued' untouched", "[worker][claim]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/claim-skip.csv", kSmallCsv);

    for (const char* status : {"failed", "done", "running"}) {
        INFO("status " << status);
        std::string job_id = InsertJobInStatus(db, cleanup, "uploads/claim-skip.csv", status);
        JobSnapshot before = Snapshot(db, job_id);
        REQUIRE_NOTHROW(pareto_nbd::ProcessOneJob(job_id, db, storage));
        JobSnapshot after = Snapshot(db, job_id);
        CHECK(after.status == before.status);
        CHECK(after.error_reason == before.error_reason);
        CHECK(after.completed_at == before.completed_at);
        CHECK(after.results == 0);
    }
}

TEST_CASE("a job id delivered twice is processed exactly once", "[worker][claim]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/claim-twice.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/claim-twice.csv", "fast");

    pareto_nbd::ProcessOneJob(job_id, db, storage);
    JobSnapshot first = Snapshot(db, job_id);
    REQUIRE(first.status == "done");
    REQUIRE(first.results == 3);
    auto started = db->execSqlSync(
        "SELECT started_at::text AS s FROM jobs WHERE id = $1::uuid", job_id)[0]["s"].as<std::string>();

    pareto_nbd::ProcessOneJob(job_id, db, storage);  // the duplicate delivery: a no-op
    JobSnapshot second = Snapshot(db, job_id);
    REQUIRE(second.status == "done");
    REQUIRE(second.completed_at == first.completed_at);
    REQUIRE(second.results == 3);
    REQUIRE(db->execSqlSync("SELECT started_at::text AS s FROM jobs WHERE id = $1::uuid",
                            job_id)[0]["s"].as<std::string>() == started);
}

TEST_CASE("the job heartbeat is refreshed while a job is processing and stops afterwards",
          "[worker][heartbeat]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString, 2);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // The fake CLI sleeps 10 s, so the job is provably running for that long.
    SetEnvW("PARETO_MCMC_CLI",
            std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/lane_sleepy_mcmc_cli.py");
    SetEnvW("PARETO_HEARTBEAT_S", "1");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/heartbeat.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/heartbeat.csv", "mcmc");

    std::thread t([&] { pareto_nbd::ProcessOneJob(job_id, db, storage); });
    bool running = WaitForStatus(db, job_id, "running", std::chrono::seconds(10));
    // Poll (rather than sleep a fixed time) until the heartbeat has advanced at least 1.5 s past
    // the claim while the job is still running. The fake CLI keeps the job running for 10 s, so
    // beats every 1 s have ample time; a scheduling hiccup only delays the observation.
    std::string mid_status;
    double lead = -1.0;
    const auto poll_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < poll_deadline) {
        try {
            auto mid = db->execSqlSync(
                "SELECT status, EXTRACT(EPOCH FROM heartbeat_at - started_at)::float8 AS lead "
                "FROM jobs WHERE id = $1::uuid",
                job_id);
            mid_status = mid[0]["status"].as<std::string>();
            lead = mid[0]["lead"].isNull() ? -1.0 : mid[0]["lead"].as<double>();
        } catch (const std::exception& e) {
            mid_status = std::string("query failed: ") + e.what();
            break;
        }
        if (mid_status != "running" || lead >= 1.5) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    t.join();
    SetEnvW("PARETO_HEARTBEAT_S", "");
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");

    REQUIRE(running);
    REQUIRE(mid_status == "running");
    // At least two 1 s beats landed while the job was still running.
    REQUIRE(lead >= 1.5);
    REQUIRE(JobStatus(db, job_id) == "done");
    // The heartbeat thread was joined before the final status update, beats only touch a
    // 'running' row, and completed_at is the wall-clock time of that update (clock_timestamp,
    // not the transaction start), so no beat can be stamped after completion -- even one that
    // was in flight when the result transaction began. Wait out two more beat intervals.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    auto end = db->execSqlSync(
        "SELECT heartbeat_at <= completed_at AS ok FROM jobs WHERE id = $1::uuid", job_id);
    REQUIRE(end[0]["ok"].as<bool>());
}

TEST_CASE("ScoreCohortAndWriteResults writes nothing when a later chunk fails",
          "[worker][batch]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    std::string job_id = InsertBareJob(db, cleanup);
    const std::string prefix = "rollback-" + job_id + "-";
    // 6000 customers: the first chunk (5000) is valid, the second carries an id that is not
    // valid UTF-8, which Postgres rejects. Nothing at all may survive the failure.
    STATIC_REQUIRE(pareto_nbd::kResultWriteChunkSize == 5000);
    auto cohort = SyntheticCohort(prefix, 6000);
    cohort.customer_id[5500] = prefix + "bad\xff";
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};

    REQUIRE_THROWS(pareto_nbd::ScoreCohortAndWriteResults(job_id, db, cohort, params));

    auto n = db->execSqlSync("SELECT count(*) AS n FROM forecast_results WHERE job_id = $1::uuid",
                             job_id);
    REQUIRE(n[0]["n"].as<long>() == 0);
    auto c = db->execSqlSync(
        "SELECT count(*) AS n FROM customers WHERE first_seen_job_id = $1::uuid", job_id);
    REQUIRE(c[0]["n"].as<long>() == 0);
}

TEST_CASE("ScoreCohortAndWriteResults writes a cohort larger than one chunk",
          "[worker][batch]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    std::string job_id = InsertBareJob(db, cleanup);
    auto cohort = SyntheticCohort("bulk-" + job_id + "-", 12000);
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};

    pareto_nbd::ScoreCohortAndWriteResults(job_id, db, cohort, params);

    auto r = db->execSqlSync(
        "SELECT count(*) AS n, "
        "count(*) FILTER (WHERE data_quality = 'insufficient_history') AS thin, "
        "count(*) FILTER (WHERE data_quality = 'ok') AS ok, "
        "count(DISTINCT customer_id) AS distinct_customers "
        "FROM forecast_results WHERE job_id = $1::uuid",
        job_id);
    REQUIRE(r[0]["n"].as<long>() == 12000);
    REQUIRE(r[0]["distinct_customers"].as<long>() == 12000);
    REQUIRE(r[0]["thin"].as<long>() == 2400);
    REQUIRE(r[0]["ok"].as<long>() == 9600);

    // Every row is joined to the right customer: spot-check exact values at both chunk edges.
    for (size_t i : {size_t{0}, size_t{4999}, size_t{5000}, size_t{11999}}) {
        INFO("customer index " << i);
        auto row = db->execSqlSync(
            "SELECT fr.p_alive, fr.expected_purchases FROM forecast_results fr "
            "JOIN customers c ON c.id = fr.customer_id "
            "WHERE fr.job_id = $1::uuid AND c.external_customer_id = $2",
            job_id, cohort.customer_id[i]);
        REQUIRE(row.size() == 1);
        double pa = pareto_nbd::p_alive(params, cohort.x[i], cohort.t_x[i], cohort.T_cal[i]);
        REQUIRE(row[0]["p_alive"].as<double>() == pa);  // exact: no precision lost in transit
        REQUIRE(row[0]["expected_purchases"].as<double>() ==
                pareto_nbd::expected_purchases(params, cohort.x[i], cohort.t_x[i],
                                               cohort.T_cal[i], 26.0, pa));
    }

    // Re-running for the same job is idempotent (ON CONFLICT (job_id, customer_id) DO NOTHING).
    pareto_nbd::ScoreCohortAndWriteResults(job_id, db, cohort, params);
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM forecast_results WHERE job_id = $1::uuid",
                            job_id)[0]["n"].as<long>() == 12000);
}

// ---------------------------------------------------------------------------------------------
// Hardening Task 2: reaper (C1b/c), lane configuration (I2), lane wiring and logging.
// ---------------------------------------------------------------------------------------------

TEST_CASE("lease and heartbeat defaults leave room for two missed beats", "[worker][reaper]") {
    STATIC_REQUIRE(pareto_nbd::kHeartbeatSeconds == 30);
    STATIC_REQUIRE(pareto_nbd::kJobLeaseSeconds == 120);
    STATIC_REQUIRE(pareto_nbd::kReaperIntervalSeconds == 30);
    STATIC_REQUIRE(pareto_nbd::kJobLeaseSeconds >= 3 * pareto_nbd::kHeartbeatSeconds);

    SetEnvW("PARETO_HEARTBEAT_S", "");
    SetEnvW("PARETO_JOB_LEASE_S", "");
    REQUIRE(pareto_nbd::HeartbeatIntervalSeconds() == pareto_nbd::kHeartbeatSeconds);
    REQUIRE(pareto_nbd::JobLeaseSeconds() == pareto_nbd::kJobLeaseSeconds);
    SetEnvW("PARETO_HEARTBEAT_S", "2");
    SetEnvW("PARETO_JOB_LEASE_S", "10");
    REQUIRE(pareto_nbd::HeartbeatIntervalSeconds() == 2);
    REQUIRE(pareto_nbd::JobLeaseSeconds() == 10);
    SetEnvW("PARETO_HEARTBEAT_S", "junk");
    SetEnvW("PARETO_JOB_LEASE_S", "0");
    REQUIRE(pareto_nbd::HeartbeatIntervalSeconds() == pareto_nbd::kHeartbeatSeconds);
    REQUIRE(pareto_nbd::JobLeaseSeconds() == pareto_nbd::kJobLeaseSeconds);
    SetEnvW("PARETO_HEARTBEAT_S", "");
    SetEnvW("PARETO_JOB_LEASE_S", "");
}

TEST_CASE("ReapStaleJobs fails running jobs whose heartbeat is older than the lease",
          "[worker][reaper]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    // status, started_at age, heartbeat_at age (seconds; negative = NULL)
    auto insert = [&](const std::string& status, int started_age, int heartbeat_age) {
        return cleanup.Track(db->execSqlSync(
                   "INSERT INTO jobs (business_id, status, upload_path, started_at, heartbeat_at) "
                   "VALUES ($1::uuid, $2, 'uploads/unused.csv', "
                   " CASE WHEN $3::int < 0 THEN NULL ELSE now() - $3::int * interval '1 second' END, "
                   " CASE WHEN $4::int < 0 THEN NULL ELSE now() - $4::int * interval '1 second' END) "
                   "RETURNING id",
                   pareto_nbd::kDefaultBusinessId, status, started_age, heartbeat_age)[0]["id"]
            .as<std::string>());
    };
    const int kLease = 600;
    std::string stale = insert("running", 3600, 3600);
    std::string fresh = insert("running", 3600, 5);           // long job, still beating
    std::string done = insert("done", 3600, 3600);            // finished: never reaped
    std::string legacy_stale = insert("running", 3600, -1);   // no beat yet: judged by started_at
    std::string legacy_young = insert("running", 5, -1);      // younger than the lease
    std::string queued = insert("queued", -1, -1);

    // Partial results for the stale job: the reaper must remove them.
    pareto_nbd::ScoreCohortAndWriteResults(stale, db, SyntheticCohort("reap-" + stale + "-", 3),
                                           pareto_nbd::ParetoNbdParams{0.7, 10.0, 0.6, 10.0});
    REQUIRE(Snapshot(db, stale).results == 3);

    int reaped = pareto_nbd::ReapStaleJobs(db, kLease);
    REQUIRE(reaped >= 2);  // other stale rows left behind by earlier runs may be reaped too

    for (const auto& id : {stale, legacy_stale}) {
        JobSnapshot s = Snapshot(db, id);
        REQUIRE(s.status == "failed");
        REQUIRE(s.error_reason == "worker interrupted, please resubmit");
        REQUIRE(s.completed_at != "<null>");
        REQUIRE(s.results == 0);
    }
    REQUIRE(Snapshot(db, fresh).status == "running");
    REQUIRE(Snapshot(db, done).status == "done");
    REQUIRE(Snapshot(db, legacy_young).status == "running");
    REQUIRE(Snapshot(db, queued).status == "queued");

    // Nothing stale is left, so a second sweep straight away reaps none of these.
    pareto_nbd::ReapStaleJobs(db, kLease);
    REQUIRE(Snapshot(db, fresh).status == "running");
}

TEST_CASE("a job the reaper failed is not resurrected by the worker that still holds it",
          "[worker][reaper]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString, 2);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    SetEnvW("PARETO_MCMC_CLI",
            std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/lane_sleepy_mcmc_cli.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/reaped-midway.csv", kSmallCsv);
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/reaped-midway.csv", "mcmc");

    std::thread t([&] { pareto_nbd::ProcessOneJob(job_id, db, storage); });
    bool running = WaitForStatus(db, job_id, "running", std::chrono::seconds(10));
    // Simulate a lease expiry while the (slow) MCMC step is still running.
    db->execSqlSync(
        "UPDATE jobs SET started_at = now() - interval '1 hour', "
        "heartbeat_at = now() - interval '1 hour' WHERE id = $1::uuid",
        job_id);
    int reaped = pareto_nbd::ReapStaleJobs(db, 600);
    t.join();
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");

    REQUIRE(running);
    REQUIRE(reaped >= 1);
    JobSnapshot s = Snapshot(db, job_id);
    REQUIRE(s.status == "failed");
    REQUIRE(s.error_reason == "worker interrupted, please resubmit");
    REQUIRE(s.results == 0);
}

TEST_CASE("ParseLaneCounts clamps both lanes to [1, 16]", "[worker][lanes][config]") {
    using pareto_nbd::ParseLaneCounts;
    auto defaults = ParseLaneCounts(nullptr, nullptr);
    REQUIRE(defaults.fast == 2);
    REQUIRE(defaults.slow == 1);
    REQUIRE(ParseLaneCounts("", "").fast == 2);
    REQUIRE(ParseLaneCounts("0", "0").fast == 1);
    REQUIRE(ParseLaneCounts("0", "0").slow == 1);  // the slow lane cannot be disabled (I2)
    REQUIRE(ParseLaneCounts("-3", "-3").fast == 1);
    REQUIRE(ParseLaneCounts("-3", "-3").slow == 1);
    REQUIRE(ParseLaneCounts("99", "99").fast == 16);
    REQUIRE(ParseLaneCounts("99", "99").slow == 16);
    REQUIRE(ParseLaneCounts("junk", "junk").fast == 2);
    REQUIRE(ParseLaneCounts("junk", "junk").slow == 1);
    REQUIRE(ParseLaneCounts("3x", "2.5").fast == 2);
    REQUIRE(ParseLaneCounts("3x", "2.5").slow == 1);
    REQUIRE(ParseLaneCounts("4", "3").fast == 4);
    REQUIRE(ParseLaneCounts("4", "3").slow == 3);
}

TEST_CASE("StartLanes wires fast threads to the fast queue and slow threads to the slow queue",
          "[worker][lanes]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString, 4);
    auto redis_enq = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis_enq) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/wiring-fast.csv", kSmallCsv);
    storage.Put("uploads/wiring-slow.csv", kSmallCsv);
    std::string fast_id = InsertJobWithMode(db, cleanup, "uploads/wiring-fast.csv", "fast");
    std::string slow_id = InsertJobWithMode(db, cleanup, "uploads/wiring-slow.csv", "mcmc");
    auto drain_queues = [&] {
        for (const std::string& q : {pareto_nbd::kTestJobQueueKey, pareto_nbd::kTestSlowJobQueueKey}) {
            while (pareto_nbd::DequeueJob(redis_enq, 1, q)) {}
        }
    };
    drain_queues();

    std::atomic<bool> stop{false};
    // One thread per lane: if either were wired to the wrong queue, its job would never run.
    auto threads = pareto_nbd::StartLanes({1, 1}, db, storage, pareto_nbd::kTestJobQueueKey,
                                          pareto_nbd::kTestSlowJobQueueKey, stop,
                                          pareto_nbd::kTestRedisUri, 1);
    bool enq = pareto_nbd::EnqueueJob(redis_enq, fast_id, pareto_nbd::kTestJobQueueKey) &&
               pareto_nbd::EnqueueJob(redis_enq, slow_id, pareto_nbd::kTestSlowJobQueueKey);
    bool fast_done = enq && WaitForStatus(db, fast_id, "done", std::chrono::seconds(20));
    bool slow_done = enq && WaitForStatus(db, slow_id, "done", std::chrono::seconds(30));
    stop = true;
    for (auto& t : threads) t.join();
    drain_queues();

    REQUIRE(threads.size() == 2);
    REQUIRE(enq);
    REQUIRE(fast_done);
    REQUIRE(slow_done);
}

TEST_CASE("LogLine writes whole lines even from many threads at once", "[worker][log]") {
    std::ostringstream captured;
    auto* old = std::cerr.rdbuf(captured.rdbuf());
    constexpr int kThreads = 8;
    constexpr int kLines = 300;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t] {
            for (int i = 0; i < kLines; ++i) {
                pareto_nbd::LogLine("lane-" + std::to_string(t) + " line " + std::to_string(i) +
                                    " " + std::string(64, 'x'));
            }
        });
    }
    for (auto& th : threads) th.join();
    std::cerr.rdbuf(old);

    std::istringstream in(captured.str());
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        INFO(line);
        REQUIRE(line.rfind("lane-", 0) == 0);
        REQUIRE(line.size() >= 64);
        REQUIRE(line.substr(line.size() - 64) == std::string(64, 'x'));
    }
    REQUIRE(n == kThreads * kLines);
}

// ---------------------------------------------------------------------------------------------
// Hardening Task 2 fix round: re-enqueue of lost 'queued' jobs.
// ---------------------------------------------------------------------------------------------

namespace {
std::vector<std::string> DrainQueue(drogon::nosql::RedisClientPtr redis, const std::string& key) {
    std::vector<std::string> ids;
    while (auto id = pareto_nbd::DequeueJob(redis, 1, key)) ids.push_back(*id);
    return ids;
}
bool Contains(const std::vector<std::string>& v, const std::string& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}
// A queued job created `age_seconds` ago; n_customers "" = NULL.
std::string InsertQueuedJob(drogon::orm::DbClientPtr db, pareto_nbd::test::ScopedJobCleanup& cleanup,
                            const std::string& fit_mode, const std::string& n_customers,
                            int age_seconds) {
    return cleanup.Track(
        db->execSqlSync(
              "INSERT INTO jobs (business_id, status, upload_path, fit_mode, n_customers, created_at) "
              "VALUES ($1::uuid, 'queued', 'uploads/requeue-unused.csv', $2, NULLIF($3, '')::int, "
              " now() - $4::int * interval '1 second') RETURNING id",
              pareto_nbd::kDefaultBusinessId, fit_mode, n_customers, age_seconds)[0]["id"]
            .as<std::string>());
}
}  // namespace

TEST_CASE("requeue defaults and env override", "[worker][requeue]") {
    STATIC_REQUIRE(pareto_nbd::kRequeueAfterSeconds == 180);
    STATIC_REQUIRE(pareto_nbd::kRequeueBatchLimit == 500);
    SetEnvW("PARETO_REQUEUE_AFTER_S", "");
    REQUIRE(pareto_nbd::RequeueAfterSeconds() == 180);
    SetEnvW("PARETO_REQUEUE_AFTER_S", "45");
    REQUIRE(pareto_nbd::RequeueAfterSeconds() == 45);
    SetEnvW("PARETO_REQUEUE_AFTER_S", "nope");
    REQUIRE(pareto_nbd::RequeueAfterSeconds() == 180);
    SetEnvW("PARETO_REQUEUE_AFTER_S", "");
}

TEST_CASE("IsInQueue reports whether a job id is on a Redis list", "[worker][requeue]") {
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis) { SKIP("Redis not reachable"); }
    DrainQueue(redis, pareto_nbd::kTestJobQueueKey);
    REQUIRE(pareto_nbd::IsInQueue(redis, "isinqueue-a", pareto_nbd::kTestJobQueueKey) == false);
    REQUIRE(pareto_nbd::EnqueueJob(redis, "isinqueue-a", pareto_nbd::kTestJobQueueKey));
    REQUIRE(pareto_nbd::IsInQueue(redis, "isinqueue-a", pareto_nbd::kTestJobQueueKey) == true);
    REQUIRE(pareto_nbd::IsInQueue(redis, "isinqueue-b", pareto_nbd::kTestJobQueueKey) == false);
    DrainQueue(redis, pareto_nbd::kTestJobQueueKey);
}

TEST_CASE("RequeueLostJobs re-pushes old queued jobs that are on neither list",
          "[worker][requeue]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string& fast = pareto_nbd::kTestJobQueueKey;
    const std::string& slow = pareto_nbd::kTestSlowJobQueueKey;
    const int kAfter = 600;
    DrainQueue(redis, fast);
    DrainQueue(redis, slow);

    std::string old_fast = InsertQueuedJob(db, cleanup, "fast", "500", 3600);
    std::string old_auto_mid = InsertQueuedJob(db, cleanup, "auto", "500", 3600);  // slow
    std::string old_auto_tiny = InsertQueuedJob(db, cleanup, "auto", "10", 3600);  // -> fast
    std::string legacy_mcmc = InsertQueuedJob(db, cleanup, "mcmc", "", 3600);  // NULL size -> slow
    std::string legacy_auto = InsertQueuedJob(db, cleanup, "auto", "", 3600);  // NULL size -> fast
    std::string already = InsertQueuedJob(db, cleanup, "fast", "5", 3600);
    std::string young = InsertQueuedJob(db, cleanup, "fast", "5", 10);
    std::string done_old = InsertQueuedJob(db, cleanup, "fast", "5", 3600);
    db->execSqlSync("UPDATE jobs SET status = 'done' WHERE id = $1::uuid", done_old);
    REQUIRE(pareto_nbd::EnqueueJob(redis, already, fast));  // still waiting on its list

    // Only this test's rows are candidates: the shared dev database may hold other queued rows,
    // which this test must neither push nor stamp.
    pareto_nbd::RequeueOptions mine;
    mine.only_job_ids = {old_fast, old_auto_mid, old_auto_tiny, legacy_mcmc,
                         legacy_auto, already,  young,         done_old};
    int pushed = pareto_nbd::RequeueLostJobs(db, redis, fast, slow, kAfter, mine);
    auto on_fast = DrainQueue(redis, fast);
    auto on_slow = DrainQueue(redis, slow);

    REQUIRE(pushed == 5);
    CHECK(Contains(on_fast, old_fast));
    CHECK(Contains(on_slow, old_auto_mid));
    CHECK(Contains(on_fast, old_auto_tiny));
    CHECK(Contains(on_slow, legacy_mcmc));
    CHECK(Contains(on_fast, legacy_auto));
    // Present already: not duplicated (exactly the one original entry).
    CHECK(std::count(on_fast.begin(), on_fast.end(), already) == 1);
    CHECK_FALSE(Contains(on_fast, young));
    CHECK_FALSE(Contains(on_slow, young));
    CHECK_FALSE(Contains(on_fast, done_old));
    CHECK_FALSE(Contains(on_slow, done_old));
    CHECK(on_fast.size() + on_slow.size() == 6);

    // `already` was only drained just now and was never re-pushed, so it is not rate-limited:
    // take it out of the picture before checking the rate limit on the re-pushed ones.
    db->execSqlSync("UPDATE jobs SET status = 'failed' WHERE id = $1::uuid", already);
    // Rate limit: the re-pushed jobs were drained (lost again), but they were re-pushed less
    // than one requeue interval ago, so the next sweep leaves them alone...
    REQUIRE(pareto_nbd::RequeueLostJobs(db, redis, fast, slow, kAfter, mine) == 0);
    REQUIRE(DrainQueue(redis, fast).empty());
    REQUIRE(DrainQueue(redis, slow).empty());
    // ...until a full interval has passed since the last push.
    db->execSqlSync("UPDATE jobs SET requeued_at = now() - interval '2 hours' WHERE id = $1::uuid",
                    old_fast);
    REQUIRE(pareto_nbd::RequeueLostJobs(db, redis, fast, slow, kAfter, mine) == 1);
    auto again = DrainQueue(redis, fast);
    REQUIRE(again.size() == 1);
    REQUIRE(again[0] == old_fast);
    REQUIRE(DrainQueue(redis, slow).empty());
}

TEST_CASE("RunReaperLoop also re-enqueues lost queued jobs", "[worker][requeue]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    auto redis_check = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis || !redis_check) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string& fast = pareto_nbd::kTestJobQueueKey;
    const std::string& slow = pareto_nbd::kTestSlowJobQueueKey;
    DrainQueue(redis_check, fast);
    DrainQueue(redis_check, slow);
    std::string lost = InsertQueuedJob(db, cleanup, "fast", "5", 3600);

    std::atomic<bool> stop{false};
    pareto_nbd::ReaperConfig cfg;
    cfg.lease_seconds = 3600;  // reap nothing that belongs to other tests
    cfg.requeue_after_seconds = 600;
    cfg.interval_seconds = 1;
    cfg.redis = redis;
    cfg.fast_queue_key = fast;
    cfg.slow_queue_key = slow;
    cfg.requeue_only_job_ids = {lost};  // never push other rows of the shared database
    std::thread loop([&] { pareto_nbd::RunReaperLoop(db, cfg, stop); });
    bool seen = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!seen && std::chrono::steady_clock::now() < deadline) {
        seen = pareto_nbd::IsInQueue(redis_check, lost, fast) == true;
        if (!seen) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    stop = true;
    loop.join();
    DrainQueue(redis_check, fast);
    DrainQueue(redis_check, slow);
    REQUIRE(seen);
}

TEST_CASE("schema dedupe keeps a running pending refit over an older queued one",
          "[worker][schema]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    const std::string schema = std::string(PROJECT_ROOT_DIR) + "/db/schema.sql";
    pareto_nbd::ApplySchema(db, schema);
    pareto_nbd::test::ScopedJobCleanup cleanup(db);  // the refits below go with their source
    std::string src = InsertBareJob(db, cleanup, "done");
    // Recreate the pre-index state (duplicates the old check-then-insert race could leave):
    // drop the index, add an older queued and a newer running refit, then re-apply the schema.
    // ApplySchema only applies an out-of-date schema, so the recorded version is reset first (an
    // old database) -- and the guard re-applies on exit, so a failing REQUIRE can never leave
    // the shared database without the index while it claims to be current.
    struct ReapplyOnExit {
        drogon::orm::DbClientPtr db;
        std::string schema;
        ~ReapplyOnExit() {
            try {
                db->execSqlSync("UPDATE schema_version SET version = 0 WHERE id = 1");
                pareto_nbd::ApplySchema(db, schema);
            } catch (...) {
            }
        }
    } reapply{db, schema};
    db->execSqlSync("UPDATE schema_version SET version = 0 WHERE id = 1");
    db->execSqlSync(std::string("DROP INDEX IF EXISTS ") + pareto_nbd::kPendingRefitIndex);
    auto refit = [&](const std::string& status, int age_seconds) {
        return db->execSqlSync(
                   "INSERT INTO jobs (business_id, status, upload_path, fit_mode, source_job_id, "
                   "created_at) VALUES ($1::uuid, $2, 'uploads/unused.csv', 'mcmc', $3::uuid, "
                   "now() - $4::int * interval '1 second') RETURNING id",
                   pareto_nbd::kDefaultBusinessId, status, src, age_seconds)[0]["id"]
            .as<std::string>();
    };
    std::string older_queued = refit("queued", 120);
    std::string newer_running = refit("running", 60);
    pareto_nbd::ApplySchema(db, schema);

    REQUIRE(JobStatus(db, newer_running) == "running");
    REQUIRE(JobStatus(db, older_queued) == "failed");
    auto idx = db->execSqlSync("SELECT count(*) AS n FROM pg_indexes WHERE indexname = $1",
                               std::string(pareto_nbd::kPendingRefitIndex));
    REQUIRE(idx[0]["n"].as<int>() == 1);
}

// ---- Task 4 (audit I3-worker, I6): non-positive spend and job-level has_clv ----

namespace {
// Positive-spend repeat customers that give the Gamma-Gamma fit enough signal, plus whatever the
// caller appends.
pareto_nbd::CustomerFeatures PositiveSpendCohort(const std::string& prefix) {
    pareto_nbd::CustomerFeatures cohort;
    cohort.has_monetary = true;
    const std::vector<double> spends = {12.0, 18.0, 25.0, 31.0, 40.0, 22.0, 55.0, 15.0, 33.0, 47.0};
    for (size_t i = 0; i < spends.size(); ++i) {
        cohort.customer_id.push_back(prefix + "pos-" + std::to_string(i));
        cohort.x.push_back(1.0 + static_cast<double>(i % 4));
        cohort.t_x.push_back(10.0 + static_cast<double>(i));
        cohort.T_cal.push_back(30.0);
        cohort.m_bar.push_back(spends[i]);
    }
    return cohort;
}
}  // namespace

TEST_CASE("a repeat customer with non-positive mean spend is clv_unavailable, never a negative ok CLV",
          "[worker][clv][i3]") {
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};
    pareto_nbd::CustomerFeatures cohort = PositiveSpendCohort("i3-");
    // Audit scenario: customer A spent 50, -80, 10. ingest_csv derives m_bar over the REPEAT
    // purchases only (the first, acquisition purchase is excluded): (-80 + 10) / 2 = -35.
    cohort.customer_id.push_back("i3-A");
    cohort.x.push_back(2.0);
    cohort.t_x.push_back(20.0);
    cohort.T_cal.push_back(30.0);
    cohort.m_bar.push_back((-80.0 + 10.0) / 2.0);
    // Exactly zero mean spend is also non-positive.
    cohort.customer_id.push_back("i3-zero");
    cohort.x.push_back(3.0);
    cohort.t_x.push_back(22.0);
    cohort.T_cal.push_back(30.0);
    cohort.m_bar.push_back(0.0);

    const auto forecast = pareto_nbd::ComputeCohortForecast(cohort, params);
    REQUIRE(forecast.has_clv);
    const size_t n = cohort.customer_id.size();
    REQUIRE(forecast.rows.size() == n);
    for (size_t i = 0; i < n; ++i) {
        const auto& row = forecast.rows[i];
        INFO("customer " << cohort.customer_id[i]);
        if (cohort.customer_id[i] == "i3-A" || cohort.customer_id[i] == "i3-zero") {
            REQUIRE(row.data_quality == "clv_unavailable");
            REQUIRE(row.clv_point == 0.0);
            REQUIRE(row.clv_lower == 0.0);
            REQUIRE(row.clv_upper == 0.0);
            REQUIRE(row.p_alive > 0.0);  // the forecast itself is still real
        } else {
            REQUIRE(row.data_quality == "ok");
            REQUIRE(row.clv_point > 0.0);
        }
    }
}

TEST_CASE("a non-positive-spend customer gets 0.0 placeholders even when intervals are present",
          "[worker][clv][i3]") {
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};
    pareto_nbd::CustomerFeatures cohort = PositiveSpendCohort("i3b-");
    cohort.customer_id.push_back("i3b-neg");
    cohort.x.push_back(2.0);
    cohort.t_x.push_back(20.0);
    cohort.T_cal.push_back(30.0);
    cohort.m_bar.push_back(-5.0);
    pareto_nbd::CountIntervals intervals;
    intervals.method = pareto_nbd::IntervalMethod::Parametric;
    intervals.lower.assign(cohort.customer_id.size(), 0.5);
    intervals.upper.assign(cohort.customer_id.size(), 2.0);
    const auto forecast = pareto_nbd::ComputeCohortForecast(cohort, params, &intervals);
    const auto& row = forecast.rows.back();
    REQUIRE(row.data_quality == "clv_unavailable");
    REQUIRE(row.clv_point == 0.0);
    REQUIRE(row.clv_lower == 0.0);
    REQUIRE(row.clv_upper == 0.0);
}

TEST_CASE("ComputeCohortForecast reports has_clv only when Gamma-Gamma was fitted",
          "[worker][clv][i6]") {
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};
    SECTION("no amount column") {
        pareto_nbd::CustomerFeatures cohort;
        cohort.has_monetary = false;
        cohort.customer_id = {"a", "b"};
        cohort.x = {2.0, 0.0};
        cohort.t_x = {20.0, 0.0};
        cohort.T_cal = {30.0, 30.0};
        REQUIRE_FALSE(pareto_nbd::ComputeCohortForecast(cohort, params).has_clv);
    }
    SECTION("amount column but every repeat customer spent nothing") {
        pareto_nbd::CustomerFeatures cohort;
        cohort.has_monetary = true;
        cohort.customer_id = {"a", "b"};
        cohort.x = {2.0, 1.0};
        cohort.t_x = {20.0, 10.0};
        cohort.T_cal = {30.0, 30.0};
        cohort.m_bar = {0.0, 0.0};
        REQUIRE_FALSE(pareto_nbd::ComputeCohortForecast(cohort, params).has_clv);
    }
    SECTION("fitted") {
        REQUIRE(pareto_nbd::ComputeCohortForecast(PositiveSpendCohort("hc-"), params).has_clv);
    }
}

TEST_CASE("ProcessOneJob persists jobs.has_clv in the same transaction as the done flip",
          "[worker][clv][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads_clv");

    auto run = [&](const std::string& key, const std::string& csv) {
        storage.Put(key, csv);
        auto rows = db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path) "
            "VALUES ($1::uuid, 'queued', $2) RETURNING id",
            pareto_nbd::kDefaultBusinessId, key);
        const std::string id = cleanup.Track(rows[0]["id"].as<std::string>());
        pareto_nbd::ProcessOneJob(id, db, storage);
        return db->execSqlSync("SELECT status, has_clv FROM jobs WHERE id = $1::uuid", id);
    };

    SECTION("spend data present -> true") {
        auto r = run("uploads/hasclv-yes.csv",
                     "customer_id,transaction_date,amount\n"
                     "A,2024-01-01,10\nA,2024-01-08,15\nA,2024-01-22,12\n"
                     "B,2024-01-01,30\nB,2024-01-15,25\n"
                     "C,2024-01-03,8\nC,2024-01-20,9\nC,2024-02-01,11\n"
                     "D,2024-01-01,4\n");
        REQUIRE(r[0]["status"].as<std::string>() == "done");
        REQUIRE_FALSE(r[0]["has_clv"].isNull());
        REQUIRE(r[0]["has_clv"].as<bool>() == true);
    }
    SECTION("no amount column -> false") {
        auto r = run("uploads/hasclv-noamount.csv",
                     "customer_id,transaction_date\n"
                     "A,2024-01-01\nA,2024-01-08\nA,2024-01-22\nB,2024-01-01\nC,2024-01-15\nC,2024-01-29\n");
        REQUIRE(r[0]["status"].as<std::string>() == "done");
        REQUIRE_FALSE(r[0]["has_clv"].isNull());
        REQUIRE(r[0]["has_clv"].as<bool>() == false);
    }
    SECTION("amount column with zero spend everywhere -> false") {
        auto r = run("uploads/hasclv-zero.csv",
                     "customer_id,transaction_date,amount\n"
                     "A,2024-01-01,0\nA,2024-01-08,0\nA,2024-01-22,0\nB,2024-01-01,0\n"
                     "C,2024-01-15,0\nC,2024-01-29,0\n");
        REQUIRE(r[0]["status"].as<std::string>() == "done");
        REQUIRE_FALSE(r[0]["has_clv"].isNull());
        REQUIRE(r[0]["has_clv"].as<bool>() == false);
    }
}

TEST_CASE("a job that never reaches done never reports has_clv", "[worker][clv][i6]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads_clv");
    auto rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) "
        "VALUES ($1::uuid, 'queued', 'uploads/hasclv-missing.csv') RETURNING id",
        pareto_nbd::kDefaultBusinessId);
    const std::string id = cleanup.Track(rows[0]["id"].as<std::string>());
    pareto_nbd::ProcessOneJob(id, db, storage);
    auto r = db->execSqlSync("SELECT status, has_clv FROM jobs WHERE id = $1::uuid", id);
    REQUIRE(r[0]["status"].as<std::string>() == "failed");
    REQUIRE(r[0]["has_clv"].isNull());
}

// ---- Hardening Task 6a: single model load, single P(alive) pass, interval paths, bounded
// ---- failure marking, requeue sweep control flow, schema lock order ----

namespace {
// 150 customers with ~60 weeks of history each (more than the 26-week backtest window), so an
// auto-interval job runs the conformal backtest: two parameter fits per job.
std::string LongHistoryCsv() {
    std::string csv = "customer_id,transaction_date,amount\n";
    for (int i = 0; i < 150; ++i) {
        const std::string id = "long-" + std::to_string(i);
        for (int day = i % 60; day <= 420; day += 21 + (i % 5) * 7) {
            csv += id + "," + pareto_nbd::ShiftIsoDate("2023-01-02", day) + "," +
                   std::to_string(5 + (i * 7 + day) % 40) + ".0\n";
        }
    }
    return csv;
}
}  // namespace

TEST_CASE("ProcessOneJob loads the ONNX model once per job, even when the backtest refits",
          "[worker][interval][onnx]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/onnx-once.csv", LongHistoryCsv());
    std::string job_id = InsertJobWithIntervalMode(db, cleanup, "uploads/onnx-once.csv", "auto");

    const uint64_t before = pareto_nbd::AmortizedModelLoadCount();
    pareto_nbd::ProcessOneJob(job_id, db, storage);
    const uint64_t loads = pareto_nbd::AmortizedModelLoadCount() - before;

    auto j = db->execSqlSync(
        "SELECT status, interval_method, COALESCE(interval_note, '') AS note FROM jobs "
        "WHERE id=$1::uuid",
        job_id);
    INFO("interval note: " << j[0]["note"].as<std::string>());
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    // Conformal means the backtest fitted the calibration cohort too: two fits, one model.
    REQUIRE(j[0]["interval_method"].as<std::string>() == "conformal");
    REQUIRE(loads == 1);
}

// ---- PIT calibration diagnostic: jobs.pit_summary is stored with the done flip ----

TEST_CASE("PitSummaryJson renders the summary, and empty for none", "[worker][pit]") {
    REQUIRE(pareto_nbd::PitSummaryJson(std::nullopt).empty());
    pareto_nbd::PitSummary s;
    s.bins = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    s.n = 55;
    s.ks = 0.125;
    s.ks_critical_5pct = 1.36 / std::sqrt(55.0);
    const auto j = nlohmann::json::parse(pareto_nbd::PitSummaryJson(s));
    REQUIRE(j["bins"] == nlohmann::json({1, 2, 3, 4, 5, 6, 7, 8, 9, 10}));
    REQUIRE(j["n"] == 55);
    REQUIRE(j["ks"].get<double>() == 0.125);
    REQUIRE(j["ks_critical_5pct"].get<double>() == s.ks_critical_5pct);
    REQUIRE(j.size() == 4);
}

namespace {
std::string PitSummaryOf(drogon::orm::DbClientPtr db, const std::string& job_id,
                         std::string* status = nullptr) {
    auto r = db->execSqlSync(
        "SELECT status, pit_summary::text AS pit FROM jobs WHERE id = $1::uuid", job_id);
    if (status) *status = r[0]["status"].as<std::string>();
    return r[0]["pit"].isNull() ? std::string("<null>") : r[0]["pit"].as<std::string>();
}
}  // namespace

TEST_CASE("a conformal job stores its backtest PIT summary with the done flip",
          "[worker][interval][pit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/pit-conformal.csv", LongHistoryCsv());
    std::string job_id = InsertJobWithIntervalMode(db, cleanup, "uploads/pit-conformal.csv", "auto");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync("SELECT status, interval_method FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].as<std::string>() == "conformal");
    const std::string pit = PitSummaryOf(db, job_id);
    INFO("pit_summary " << pit);
    REQUIRE(pit != "<null>");
    const auto s = nlohmann::json::parse(pit);
    REQUIRE(s["bins"].is_array());
    REQUIRE(s["bins"].size() == static_cast<size_t>(pareto_nbd::kPitBins));
    int64_t total = 0;
    for (const auto& b : s["bins"]) total += b.get<int64_t>();
    REQUIRE(s["n"].get<int64_t>() == total);
    REQUIRE(total >= pareto_nbd::kMinPitSamples);
    REQUIRE(s["ks"].get<double>() >= 0.0);
    REQUIRE(s["ks"].get<double>() <= 1.0);
    REQUIRE(s["ks_critical_5pct"].get<double>() ==
            1.36 / std::sqrt(static_cast<double>(total)));
    // Stored exactly as PitSummaryJson renders it (no derived fields: calibrated is the API's).
    REQUIRE_FALSE(s.contains("calibrated"));
}

TEST_CASE("pit_summary stays NULL when the backtest cannot run, intervals are off, or the job fails",
          "[worker][interval][pit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    std::string status;

    SECTION("tiny upload: the backtest is infeasible, parametric fallback") {
        storage.Put("uploads/pit-tiny.csv", kSmallCsv);
        const std::string id = InsertJobWithIntervalMode(db, cleanup, "uploads/pit-tiny.csv", "auto");
        pareto_nbd::ProcessOneJob(id, db, storage);
        REQUIRE(PitSummaryOf(db, id, &status) == "<null>");
        REQUIRE(status == "done");
    }
    SECTION("interval_mode none on a long upload") {
        storage.Put("uploads/pit-none.csv", LongHistoryCsv());
        const std::string id = InsertJobWithIntervalMode(db, cleanup, "uploads/pit-none.csv", "none");
        pareto_nbd::ProcessOneJob(id, db, storage);
        REQUIRE(PitSummaryOf(db, id, &status) == "<null>");
        REQUIRE(status == "done");
    }
    SECTION("interval_mode parametric on a long upload") {
        storage.Put("uploads/pit-para.csv", LongHistoryCsv());
        const std::string id =
            InsertJobWithIntervalMode(db, cleanup, "uploads/pit-para.csv", "parametric");
        pareto_nbd::ProcessOneJob(id, db, storage);
        REQUIRE(PitSummaryOf(db, id, &status) == "<null>");
        REQUIRE(status == "done");
    }
    SECTION("failed job (missing upload)") {
        const std::string id =
            InsertJobWithIntervalMode(db, cleanup, "uploads/pit-missing-file.csv", "auto");
        pareto_nbd::ProcessOneJob(id, db, storage);
        REQUIRE(PitSummaryOf(db, id, &status) == "<null>");
        REQUIRE(status == "failed");
    }
}

TEST_CASE("a conformal job reaped mid-run never exposes a PIT summary", "[worker][interval][pit]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString, 2);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    // A slow (10 s) fake MCMC fit keeps the job running long enough to reap it; the upload is
    // long enough that, unreaped, the job would end conformal with a PIT summary.
    SetEnvW("PARETO_MCMC_CLI",
            std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/lane_sleepy_mcmc_cli.py");
    storage.Put("uploads/pit-reaped.csv", LongHistoryCsv());
    const std::string id = InsertJobWithMode(db, cleanup, "uploads/pit-reaped.csv", "mcmc");

    std::thread t([&] { pareto_nbd::ProcessOneJob(id, db, storage); });
    const bool running = WaitForStatus(db, id, "running", std::chrono::seconds(10));
    db->execSqlSync(
        "UPDATE jobs SET started_at = now() - interval '1 hour', "
        "heartbeat_at = now() - interval '1 hour' WHERE id = $1::uuid",
        id);
    const int reaped = pareto_nbd::ReapStaleJobs(db, 600);
    t.join();
    SetEnvW("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");

    REQUIRE(running);
    REQUIRE(reaped >= 1);
    std::string status;
    REQUIRE(PitSummaryOf(db, id, &status) == "<null>");
    REQUIRE(status == "failed");
    // It was the reaper that failed it, and the worker's whole result transaction (results,
    // done flip, PIT summary) rolled back.
    const JobSnapshot s = Snapshot(db, id);
    REQUIRE(s.error_reason == pareto_nbd::kWorkerInterruptedReason);
    REQUIRE(s.error_reason == "worker interrupted, please resubmit");
    REQUIRE(s.results == 0);
}

TEST_CASE("ComputeCohortForecast gives identical rows with a precomputed P(alive)",
          "[worker][alive]") {
    const pareto_nbd::ParetoNbdParams params{0.7, 10.0, 0.6, 10.0};
    pareto_nbd::CustomerFeatures cohort = PositiveSpendCohort("alive-");
    cohort.customer_id.push_back("alive-x0");
    cohort.x.push_back(0.0);
    cohort.t_x.push_back(0.0);
    cohort.T_cal.push_back(30.0);
    cohort.m_bar.push_back(0.0);
    pareto_nbd::CountIntervals intervals;
    intervals.method = pareto_nbd::IntervalMethod::Parametric;
    intervals.lower.assign(cohort.customer_id.size(), 0.5);
    intervals.upper.assign(cohort.customer_id.size(), 2.0);

    auto same = [](const pareto_nbd::CohortForecast& a, const pareto_nbd::CohortForecast& b) {
        REQUIRE(a.rows.size() == b.rows.size());
        REQUIRE(a.model_params_json == b.model_params_json);
        REQUIRE(a.has_clv == b.has_clv);
        for (size_t i = 0; i < a.rows.size(); ++i) {
            INFO("row " << i);
            REQUIRE(a.rows[i].p_alive == b.rows[i].p_alive);
            REQUIRE(a.rows[i].expected_purchases == b.rows[i].expected_purchases);
            REQUIRE(a.rows[i].clv_point == b.rows[i].clv_point);
            REQUIRE(a.rows[i].clv_lower == b.rows[i].clv_lower);
            REQUIRE(a.rows[i].clv_upper == b.rows[i].clv_upper);
            REQUIRE(a.rows[i].data_quality == b.rows[i].data_quality);
        }
    };
    const auto alive = pareto_nbd::AliveProbabilities(params, cohort);
    same(pareto_nbd::ComputeCohortForecast(cohort, params, &intervals),
         pareto_nbd::ComputeCohortForecast(cohort, params, &intervals, &alive));

    // Overflowing parameters: the precomputed NaN marks the same forecast_unavailable rows.
    const pareto_nbd::ParetoNbdParams overflow{0.7, 1e-6, 0.6, 100.0};
    const auto alive_o = pareto_nbd::AliveProbabilities(overflow, cohort);
    same(pareto_nbd::ComputeCohortForecast(cohort, overflow, &intervals),
         pareto_nbd::ComputeCohortForecast(cohort, overflow, &intervals, &alive_o));

    // And the precomputed values really are what is used.
    const std::vector<double> none(cohort.customer_id.size(),
                                   std::numeric_limits<double>::quiet_NaN());
    for (const auto& row : pareto_nbd::ComputeCohortForecast(cohort, params, &intervals, &none).rows) {
        REQUIRE(row.data_quality == "forecast_unavailable");
    }
}

TEST_CASE("interval_mode=parametric through the worker records parametric with no note",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-parametric.csv", kSmallCsv);
    std::string job_id =
        InsertJobWithIntervalMode(db, cleanup, "uploads/interval-parametric.csv", "parametric");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note FROM jobs WHERE id=$1::uuid", job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].as<std::string>() == "parametric");
    // Parametric was asked for, so nothing fell back: no note.
    REQUIRE(j[0]["interval_note"].isNull());
    auto r = db->execSqlSync(
        "SELECT count(*) FILTER (WHERE clv_upper > clv_lower) AS wide FROM forecast_results "
        "WHERE job_id=$1::uuid",
        job_id);
    REQUIRE(r[0]["wide"].as<long>() > 0);
}

TEST_CASE("interval_mode=none on an upload without an amount column records nothing",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    storage.Put("uploads/interval-none-noamount.csv",
                "customer_id,transaction_date\n"
                "A,2024-01-01\nA,2024-01-08\nA,2024-01-22\nB,2024-01-01\nC,2024-01-15\nC,2024-01-29\n");
    std::string job_id =
        InsertJobWithIntervalMode(db, cleanup, "uploads/interval-none-noamount.csv", "none");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note, has_clv FROM jobs WHERE id=$1::uuid",
        job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].isNull());
    REQUIRE(j[0]["interval_note"].isNull());
    REQUIRE(j[0]["has_clv"].as<bool>() == false);
}

TEST_CASE("a cohort whose spend model cannot be fitted gets no range and the spend-model note",
          "[worker][interval]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    // An amount column, but every repeat customer spent nothing: Gamma-Gamma cannot be fitted.
    storage.Put("uploads/interval-gg-fail.csv",
                "customer_id,transaction_date,amount\n"
                "A,2024-01-01,0\nA,2024-01-08,0\nA,2024-01-22,0\nB,2024-01-01,0\n"
                "C,2024-01-15,0\nC,2024-01-29,0\n");
    std::string job_id =
        InsertJobWithIntervalMode(db, cleanup, "uploads/interval-gg-fail.csv", "auto");

    pareto_nbd::ProcessOneJob(job_id, db, storage);

    auto j = db->execSqlSync(
        "SELECT status, interval_method, interval_note, has_clv FROM jobs WHERE id=$1::uuid",
        job_id);
    REQUIRE(j[0]["status"].as<std::string>() == "done");
    REQUIRE(j[0]["interval_method"].isNull());
    REQUIRE(j[0]["interval_note"].as<std::string>() ==
            "No CLV figures (spend model could not be fitted) - no CLV range.");
    REQUIRE(j[0]["has_clv"].as<bool>() == false);
}

TEST_CASE("MarkJobFailed gives up after its bounded wait instead of blocking on a row lock",
          "[worker][markfailed]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto locker = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db || !locker) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    STATIC_REQUIRE(pareto_nbd::kMarkFailedWait == std::chrono::seconds(30));

    const std::string held = InsertBareJob(db, cleanup, "running");
    bool marked = true;
    double waited = 0.0;
    {
        // Another session holds the job row, as a stuck transaction would.
        auto trans = locker->newTransaction();
        trans->execSqlSync("SELECT id FROM jobs WHERE id = $1::uuid FOR UPDATE", held);
        const auto t0 = std::chrono::steady_clock::now();
        marked = pareto_nbd::MarkJobFailed(db, held, "boom", std::chrono::milliseconds(1000));
        waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }  // the lock is released here (COMMIT)
    REQUIRE_FALSE(marked);
    REQUIRE(waited >= 0.9);
    REQUIRE(waited < 10.0);
    // The UPDATE was not cancelled, only no longer waited for: it lands once the lock is gone.
    bool landed = false;
    for (int i = 0; i < 100 && !landed; ++i) {
        landed = JobStatus(db, held) == "failed";
        if (!landed) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    REQUIRE(landed);

    // Unobstructed: done at once, and only a 'running' job is touched.
    const std::string running = InsertBareJob(db, cleanup, "running");
    REQUIRE(pareto_nbd::MarkJobFailed(db, running, "boom"));
    REQUIRE(JobStatus(db, running) == "failed");
    const std::string done = InsertBareJob(db, cleanup, "done");
    REQUIRE(pareto_nbd::MarkJobFailed(db, done, "boom"));
    REQUIRE(JobStatus(db, done) == "done");
    // A malformed id is an error reply, not an exception.
    REQUIRE_FALSE(pareto_nbd::MarkJobFailed(db, "not-a-uuid", "boom"));
}

TEST_CASE("ResolveQueueMembership falls back to LRANGE only on an error reply",
          "[worker][requeue][queue]") {
    using pareto_nbd::QueueQuery;
    using pareto_nbd::RedisReplyKind;
    int lrange_calls = 0;
    auto lrange = [&lrange_calls](QueueQuery q) {
        return std::function<QueueQuery()>([&lrange_calls, q] {
            ++lrange_calls;
            return q;
        });
    };
    auto lpos = [](QueueQuery q) { return std::function<QueueQuery()>([q] { return q; }); };

    // LPOS answered: final, no second query.
    REQUIRE(pareto_nbd::ResolveQueueMembership(lpos({RedisReplyKind::Answer, true}),
                                               lrange({RedisReplyKind::Answer, false})) == true);
    REQUIRE(pareto_nbd::ResolveQueueMembership(lpos({RedisReplyKind::Answer, false}),
                                               lrange({RedisReplyKind::Answer, true})) == false);
    REQUIRE(lrange_calls == 0);
    // LPOS rejected (an old Redis): LRANGE decides.
    REQUIRE(pareto_nbd::ResolveQueueMembership(lpos({RedisReplyKind::ErrorReply, false}),
                                               lrange({RedisReplyKind::Answer, true})) == true);
    REQUIRE(lrange_calls == 1);
    REQUIRE_FALSE(pareto_nbd::ResolveQueueMembership(lpos({RedisReplyKind::ErrorReply, false}),
                                                     lrange({RedisReplyKind::NoReply, false}))
                      .has_value());
    REQUIRE(lrange_calls == 2);
    // No reply (timeout, broken connection): unknown at once, never a second 5-second wait.
    REQUIRE_FALSE(pareto_nbd::ResolveQueueMembership(lpos({RedisReplyKind::NoReply, false}),
                                                     lrange({RedisReplyKind::Answer, false}))
                      .has_value());
    REQUIRE(lrange_calls == 2);
}

TEST_CASE("IsInQueue reports unknown when the key is not a list (error replies to both queries)",
          "[worker][requeue][queue]") {
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis) { SKIP("Redis not reachable"); }
    const std::string key = "pareto_nbd:jobs:test_not_a_list";
    auto display = [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); };
    redis->execCommandSync<std::string>(display, "SET %s %s", key.c_str(), "x");
    const auto r = pareto_nbd::IsInQueue(redis, "some-id", key);
    redis->execCommandSync<std::string>(display, "DEL %s", key.c_str());
    REQUIRE_FALSE(r.has_value());
}

TEST_CASE("RequeueLostJobs ends the sweep at the first unanswerable membership check",
          "[worker][requeue]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    const std::string& fast = pareto_nbd::kTestJobQueueKey;
    const std::string& slow = pareto_nbd::kTestSlowJobQueueKey;
    DrainQueue(redis, fast);
    DrainQueue(redis, slow);
    // Oldest first: a, then b, then c.
    const std::string a = InsertQueuedJob(db, cleanup, "fast", "5", 3600);
    const std::string b = InsertQueuedJob(db, cleanup, "fast", "5", 3500);
    const std::string c = InsertQueuedJob(db, cleanup, "fast", "5", 3400);

    pareto_nbd::RequeueOptions opts;
    opts.only_job_ids = {a, b, c};
    std::vector<std::string> asked;

    SECTION("Redis never answers: one probe, nothing pushed") {
        opts.probe = [&](const std::string& id, const std::string&) -> std::optional<bool> {
            asked.push_back(id);
            return std::nullopt;
        };
        REQUIRE(pareto_nbd::RequeueLostJobs(db, redis, fast, slow, 600, opts) == 0);
        REQUIRE(asked.size() == 1);
        REQUIRE(asked[0] == a);
    }
    SECTION("Redis stops answering at the second job: the first is still pushed") {
        opts.probe = [&](const std::string& id, const std::string&) -> std::optional<bool> {
            asked.push_back(id);
            if (id == a) return false;
            return std::nullopt;
        };
        REQUIRE(pareto_nbd::RequeueLostJobs(db, redis, fast, slow, 600, opts) == 1);
        REQUIRE(asked == std::vector<std::string>{a, a, b});
        const auto pushed = DrainQueue(redis, fast);
        REQUIRE(pushed == std::vector<std::string>{a});
    }
    SECTION("a failed push ends the sweep too") {
        // RPUSH onto a key holding a string gets a WRONGTYPE error reply.
        const std::string broken = "pareto_nbd:jobs:test_broken_fast_queue";
        auto display = [](const drogon::nosql::RedisResult& r) {
            return r.getStringForDisplaying();
        };
        redis->execCommandSync<std::string>(display, "SET %s %s", broken.c_str(), "x");
        opts.probe = [&](const std::string& id, const std::string&) -> std::optional<bool> {
            asked.push_back(id);
            return false;
        };
        const int pushed = pareto_nbd::RequeueLostJobs(db, redis, broken, slow, 600, opts);
        redis->execCommandSync<std::string>(display, "DEL %s", broken.c_str());
        REQUIRE(pushed == 0);
        REQUIRE(asked == std::vector<std::string>{a, a});
    }
    SECTION("the stop flag ends the sweep before any job") {
        std::atomic<bool> stop{true};
        opts.stop = &stop;
        opts.probe = [&](const std::string& id, const std::string&) -> std::optional<bool> {
            asked.push_back(id);
            return false;
        };
        REQUIRE(pareto_nbd::RequeueLostJobs(db, redis, fast, slow, 600, opts) == 0);
        REQUIRE(asked.empty());
    }
    DrainQueue(redis, fast);
    DrainQueue(redis, slow);
}

TEST_CASE("schema.sql locks jobs before forecast_results (worker transaction lock order)",
          "[worker][schema]") {
    std::ifstream f(std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    REQUIRE(f);
    const std::string sql((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // Statements only (comments stripped), so a comment mentioning a table cannot fool the test.
    std::string code;
    std::istringstream lines(sql);
    for (std::string line; std::getline(lines, line);) {
        const auto dash = line.find("--");
        code += (dash == std::string::npos ? line : line.substr(0, dash)) + "\n";
    }
    const size_t first_results_lock = (std::min)(code.find("ALTER TABLE forecast_results"),
                                                 code.find("ON forecast_results"));
    REQUIRE(first_results_lock != std::string::npos);
    for (const char* jobs_stmt : {"ALTER TABLE jobs", "UPDATE jobs", "ON jobs"}) {
        INFO(jobs_stmt);
        REQUIRE(code.rfind(jobs_stmt) != std::string::npos);
        REQUIRE(code.rfind(jobs_stmt) < first_results_lock);
    }
}

// ---------------------------------------------------------------------------------------------
// Ops hardening 2, Task 2 fixes: mixed-version safety. A worker re-checks the database's schema
// row before claiming jobs (cached for the recheck interval) and claims nothing while it is
// incompatible, so the jobs stay queued for a matching worker instead of failing.
// ---------------------------------------------------------------------------------------------

TEST_CASE("WorkerSchemaGate caches the schema check and refuses when incompatible",
          "[worker][compat]") {
    int reads = 0;
    pareto_nbd::SchemaVersions db_versions{3, 3};
    bool throw_on_read = false;
    auto reader = [&] {
        ++reads;
        if (throw_on_read) throw std::runtime_error("database down");
        return db_versions;
    };

    pareto_nbd::WorkerSchemaGate cached(reader, 3, std::chrono::seconds(30));
    REQUIRE(cached.MayClaim());
    db_versions = {3, 4};  // a newer api_server raised the minimum...
    REQUIRE(cached.MayClaim());  // ...unseen until the recheck interval has passed
    REQUIRE(reads == 1);

    reads = 0;
    pareto_nbd::WorkerSchemaGate every_time(reader, 3, std::chrono::milliseconds(0));
    REQUIRE_FALSE(every_time.MayClaim());  // too old for the database: stop claiming
    db_versions = {2, 0};
    REQUIRE_FALSE(every_time.MayClaim());  // database older than the worker
    db_versions = {4, 3};
    REQUIRE(every_time.MayClaim());  // newer database that still admits this worker
    throw_on_read = true;
    REQUIRE_FALSE(every_time.MayClaim());  // cannot tell: do not claim
    REQUIRE(reads == 4);
}

TEST_CASE("RunWorkerLoop claims nothing while the schema gate refuses", "[worker][compat]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db) { SKIP("Postgres not reachable"); }
    if (!redis) { SKIP("Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    pareto_nbd::LocalDiskStorage storage("./data/test_worker_uploads");
    std::string job_id = InsertJobWithMode(db, cleanup, "uploads/never-read.csv", "fast");
    REQUIRE(pareto_nbd::EnqueueJob(redis, job_id, pareto_nbd::kTestJobQueueKey));

    // This worker is built for version 3, the database demands at least 4.
    pareto_nbd::WorkerSchemaGate gate(
        [] { return pareto_nbd::SchemaVersions{4, 4}; }, 3, std::chrono::milliseconds(0));
    std::atomic<bool> stop{false};
    std::thread t([&] {
        pareto_nbd::RunWorkerLoop(redis, db, storage, pareto_nbd::kTestJobQueueKey, stop, 1,
                                  &gate);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    stop = true;
    t.join();

    // Untouched: still queued in the database and still on the queue.
    REQUIRE(JobStatus(db, job_id) == "queued");
    auto popped = pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey);
    REQUIRE(popped.has_value());
    REQUIRE(*popped == job_id);
}

// ---- Ops hardening 2, Task 3: retention in the worker ----

namespace {

const char* const kRetentionRoot = "./data/test_worker_uploads";

// A queued job with a fresh upload key, the given fit mode and retention choice.
std::string InsertRetentionJob(drogon::orm::DbClientPtr db, pareto_nbd::test::ScopedJobCleanup& c,
                               pareto_nbd::UploadStorage& storage, const std::string& csv,
                               const std::string& fit_mode, const std::string& mode,
                               const std::string& days, std::string* key_out) {
    const std::string key = "uploads/ret-" + drogon::utils::getUuid() + ".csv";
    storage.Put(key, csv);
    if (key_out) *key_out = key;
    return c.Track(db->execSqlSync(
                         "INSERT INTO jobs (business_id, status, upload_path, fit_mode, "
                         "retention_mode, retention_days) "
                         "VALUES ($1::uuid, 'queued', $2, $3, $4, NULLIF($5, '')::int) RETURNING id",
                         pareto_nbd::kDefaultBusinessId, key, fit_mode, mode, days)[0]["id"]
                       .as<std::string>());
}

struct RetentionRow {
    std::string status;
    bool expire_null = true;
    bool deleted_null = true;
    bool draws_null = true;
    double expire_minus_completed_days = -1;  // files_expire_at - completed_at, in days
    int64_t results = 0;
};

RetentionRow ReadRetention(drogon::orm::DbClientPtr db, const std::string& id) {
    auto r = db->execSqlSync(
        "SELECT status, files_expire_at IS NULL AS en, files_deleted_at IS NULL AS dn, "
        "mcmc_draws_path IS NULL AS drn, "
        "COALESCE(EXTRACT(EPOCH FROM files_expire_at - completed_at) / 86400.0, -1)::float8 AS d, "
        "(SELECT count(*) FROM forecast_results WHERE job_id = j.id) AS n "
        "FROM jobs j WHERE id = $1::uuid",
        id);
    RetentionRow row;
    row.status = r[0]["status"].as<std::string>();
    row.expire_null = r[0]["en"].as<bool>();
    row.deleted_null = r[0]["dn"].as<bool>();
    row.draws_null = r[0]["drn"].as<bool>();
    row.expire_minus_completed_days = r[0]["d"].as<double>();
    row.results = r[0]["n"].as<int64_t>();
    return row;
}

// Wraps LocalDiskStorage but never removes anything (a file locked by another process).
class UndeletableStorage : public pareto_nbd::UploadStorage {
public:
    explicit UndeletableStorage(std::string root) : inner_(std::move(root)) {}
    void Put(const std::string& k, std::string_view b) override { inner_.Put(k, b); }
    bool Exists(const std::string& k) override { return inner_.Exists(k); }
    void Remove(const std::string&) override {}
    std::string GetPath(const std::string& k) override { return inner_.GetPath(k); }

private:
    pareto_nbd::LocalDiskStorage inner_;
};

}  // namespace

TEST_CASE("retention=delete: the worker deletes the upload and the draws once the job is done",
          "[worker][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRetentionRoot);
    pareto_nbd::LocalDiskStorage storage(kRetentionRoot);
    SetEnvW("PARETO_MCMC_CLI",
            std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py");
    std::string key;
    const std::string id =
        InsertRetentionJob(db, cleanup, storage, kSmallCsv, "mcmc", "delete", "", &key);

    pareto_nbd::ProcessOneJob(id, db, storage);

    const RetentionRow row = ReadRetention(db, id);
    REQUIRE(row.status == "done");
    REQUIRE(row.results == 3);  // the results stay
    REQUIRE_FALSE(storage.Exists(key));
    REQUIRE_FALSE(row.deleted_null);
    REQUIRE(row.draws_null);
    REQUIRE_FALSE(storage.Exists("mcmc/" + id + "_draws.npz"));
    REQUIRE_FALSE(storage.Exists("mcmc/" + id + "_cohort.csv"));
    REQUIRE_FALSE(storage.Exists("mcmc/" + id + "_fit.json"));
    REQUIRE_FALSE(row.expire_null);
    REQUIRE(row.expire_minus_completed_days == 0.0);
}

TEST_CASE("retention=keep: the done flip sets files_expire_at = completed_at + retention_days",
          "[worker][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRetentionRoot);
    pareto_nbd::LocalDiskStorage storage(kRetentionRoot);
    std::string key;
    const std::string id =
        InsertRetentionJob(db, cleanup, storage, kSmallCsv, "fast", "keep", "5", &key);

    pareto_nbd::ProcessOneJob(id, db, storage);

    const RetentionRow row = ReadRetention(db, id);
    REQUIRE(row.status == "done");
    REQUIRE(row.expire_minus_completed_days == 5.0);
    REQUIRE(row.deleted_null);
    REQUIRE(storage.Exists(key));
}

TEST_CASE("a failed job: deleted at once with retention=delete, else expires after its days",
          "[worker][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRetentionRoot);
    pareto_nbd::LocalDiskStorage storage(kRetentionRoot);
    const std::string bad = "customer_id,amount\nA,10.0\n";  // no transaction_date
    std::string k_del, k_keep;
    const std::string del = InsertRetentionJob(db, cleanup, storage, bad, "fast", "delete", "", &k_del);
    const std::string keep =
        InsertRetentionJob(db, cleanup, storage, bad, "fast", "keep", "3", &k_keep);

    pareto_nbd::ProcessOneJob(del, db, storage);
    pareto_nbd::ProcessOneJob(keep, db, storage);

    const RetentionRow d = ReadRetention(db, del);
    REQUIRE(d.status == "failed");
    REQUIRE_FALSE(storage.Exists(k_del));
    REQUIRE_FALSE(d.deleted_null);
    const RetentionRow k = ReadRetention(db, keep);
    REQUIRE(k.status == "failed");
    REQUIRE(storage.Exists(k_keep));
    REQUIRE(k.deleted_null);
    REQUIRE(k.expire_minus_completed_days == 3.0);
}

TEST_CASE("a file that cannot be deleted never fails the job, and the sweep retries it",
          "[worker][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRetentionRoot);
    UndeletableStorage stuck(kRetentionRoot);
    std::string key;
    const std::string id =
        InsertRetentionJob(db, cleanup, stuck, kSmallCsv, "fast", "delete", "", &key);

    pareto_nbd::ProcessOneJob(id, db, stuck);

    RetentionRow row = ReadRetention(db, id);
    REQUIRE(row.status == "done");
    REQUIRE(row.results == 3);
    REQUIRE(stuck.Exists(key));
    REQUIRE(row.deleted_null);    // not recorded as deleted...
    REQUIRE_FALSE(row.expire_null);  // ...but scheduled again, an hour on (a stuck job must not
                                     // head every sweep), so the sweep picks it up then

    pareto_nbd::LocalDiskStorage storage(kRetentionRoot);
    pareto_nbd::RetentionSweepOptions only;
    only.only_job_ids = {id};
    auto soon = pareto_nbd::RunRetentionSweep(db, storage, pareto_nbd::RetentionSettings(),
                                              std::nullopt, only);
    REQUIRE(soon.files_released == 0);  // not due yet
    REQUIRE(storage.Exists(key));
    auto r = pareto_nbd::RunRetentionSweep(
        db, storage, pareto_nbd::RetentionSettings(),
        std::chrono::system_clock::now() + std::chrono::hours(24), only);
    REQUIRE(r.files_released == 1);
    REQUIRE_FALSE(storage.Exists(key));
    REQUIRE_FALSE(ReadRetention(db, id).deleted_null);
}

TEST_CASE("ReapStaleJobs makes a retention=delete job's files due at once", "[worker][retention]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);
    auto insert = [&](const std::string& mode, const std::string& days) {
        return cleanup.Track(db->execSqlSync(
            "INSERT INTO jobs (business_id, status, upload_path, started_at, heartbeat_at, "
            "retention_mode, retention_days) VALUES ($1::uuid, 'running', 'uploads/unused.csv', "
            "now() - interval '2 hours', now() - interval '2 hours', $2, NULLIF($3, '')::int) "
            "RETURNING id",
            pareto_nbd::kDefaultBusinessId, mode, days)[0]["id"].as<std::string>());
    };
    const std::string del = insert("delete", "");
    const std::string keep = insert("keep", "4");
    REQUIRE(pareto_nbd::ReapStaleJobs(db, 3600) >= 2);
    REQUIRE(ReadRetention(db, del).expire_minus_completed_days == 0.0);
    REQUIRE(ReadRetention(db, keep).expire_minus_completed_days == 4.0);
}

TEST_CASE("RunReaperLoop runs the retention sweep", "[worker][retention][reaper]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRetentionRoot);
    pareto_nbd::LocalDiskStorage storage(kRetentionRoot);
    const std::string key = "uploads/ret-" + drogon::utils::getUuid() + ".csv";
    storage.Put(key, "x");
    const std::string id = cleanup.Track(db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, completed_at, retention_days, "
        "files_expire_at) VALUES ($1::uuid, 'done', $2, now(), 1, now() - interval '1 minute') "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId, key)[0]["id"].as<std::string>());

    std::atomic<bool> stop{false};
    pareto_nbd::ReaperConfig cfg;
    cfg.lease_seconds = 3600;  // reap nothing that belongs to other tests
    cfg.interval_seconds = 1;
    cfg.storage = &storage;
    cfg.retention = pareto_nbd::RetentionSettings();
    cfg.retention_only_job_ids = {id};
    std::thread loop([&] { pareto_nbd::RunReaperLoop(db, cfg, stop); });
    bool gone = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!gone && std::chrono::steady_clock::now() < deadline) {
        gone = !storage.Exists(key);
        if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    stop = true;
    loop.join();
    REQUIRE(gone);
    REQUIRE_FALSE(ReadRetention(db, id).deleted_null);
}
