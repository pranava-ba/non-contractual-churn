#include <catch2/catch_test_macros.hpp>
#include <drogon/utils/Utilities.h>

#include <atomic>
#include <filesystem>
#include <system_error>
#include <chrono>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "pareto_nbd/db.hpp"
#include "pareto_nbd/retention.hpp"
#include "pareto_nbd/storage.hpp"
#include "job_cleanup.hpp"
#include "scoped_env.hpp"

// Ops hardening 2, Task 3: retention settings, the per-upload choice, the delete routine and the
// retention sweep. Every database test scopes the sweep to its own jobs (only_job_ids) and
// removes what it creates (ScopedJobCleanup with this file's storage root).

using pareto_nbd::DeleteJobOutcome;
using pareto_nbd::RetentionSettings;
using pareto_nbd::test::ScopedEnv;

namespace {

const char* const kRoot = "./data/test_retention_uploads";

struct RetentionEnv {
    ScopedEnv days, max_days, results, sweep;
    RetentionEnv(std::optional<std::string> d, std::optional<std::string> m,
                 std::optional<std::string> r, std::optional<std::string> s)
        : days("PARETO_UPLOAD_RETENTION_DAYS", std::move(d)),
          max_days("PARETO_UPLOAD_RETENTION_MAX_DAYS", std::move(m)),
          results("PARETO_RESULTS_RETENTION_DAYS", std::move(r)),
          sweep("PARETO_RETENTION_SWEEP_S", std::move(s)) {}
};

drogon::orm::DbClientPtr Db() {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (db) pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    return db;
}

std::string NewKey(const std::string& prefix) {
    return prefix + "/" + drogon::utils::getUuid() + (prefix == "uploads" ? ".csv" : ".npz");
}

// A job row. retention_days "" is NULL. completed_at is now() minus `age` for a finished job.
std::string InsertJob(const drogon::orm::DbClientPtr& db, pareto_nbd::test::ScopedJobCleanup& c,
                      const std::string& status, const std::string& upload_path,
                      const std::string& mode = "keep", const std::string& days = "",
                      const std::string& age = "0 seconds") {
    return c.Track(db->execSqlSync(
                         "INSERT INTO jobs (business_id, status, upload_path, retention_mode, "
                         "retention_days, completed_at) VALUES ($1::uuid, $2, $3, $4, "
                         "NULLIF($5, '')::int, CASE WHEN $2 IN ('done','failed') "
                         "THEN now() - $6::interval END) RETURNING id",
                         pareto_nbd::kDefaultBusinessId, status, upload_path, mode, days, age)[0]["id"]
                       .as<std::string>());
}

// One forecast_results row of job_id for the customer with this external id (upserted the way
// the worker does: the first job to see a customer owns it).
void AddResult(const drogon::orm::DbClientPtr& db, const std::string& job_id,
               const std::string& external_id) {
    db->execSqlSync(
        "WITH up AS (INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "VALUES ($1::uuid, $2, $3::uuid) ON CONFLICT (business_id, external_customer_id) "
        "DO UPDATE SET external_customer_id = EXCLUDED.external_customer_id "
        "RETURNING id, external_customer_id) "
        "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
        "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params) "
        "SELECT $3::uuid, up.id, up.external_customer_id, 1, 0.5, 1, 1, 1, '{}'::jsonb FROM up",
        pareto_nbd::kDefaultBusinessId, external_id, job_id);
}

int64_t Count(const drogon::orm::DbClientPtr& db, const std::string& sql, const std::string& arg) {
    return db->execSqlSync(sql, arg)[0][0].as<int64_t>();
}

bool JobExists(const drogon::orm::DbClientPtr& db, const std::string& id) {
    return Count(db, "SELECT count(*) FROM jobs WHERE id = $1::uuid", id) == 1;
}

bool FilesDeleted(const drogon::orm::DbClientPtr& db, const std::string& id) {
    return !db->execSqlSync("SELECT files_deleted_at FROM jobs WHERE id = $1::uuid", id)[0][0]
                .isNull();
}

pareto_nbd::RetentionSweepOptions Only(std::vector<std::string> ids) {
    pareto_nbd::RetentionSweepOptions o;
    o.only_job_ids = std::move(ids);
    return o;
}

std::chrono::system_clock::time_point InDays(int days) {
    return std::chrono::system_clock::now() + std::chrono::hours(24 * days);
}

}  // namespace

// ---- settings ----

TEST_CASE("RetentionSettingsFromEnv defaults", "[retention][settings]") {
    RetentionEnv env(std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    std::ostringstream warn;
    const RetentionSettings s = pareto_nbd::RetentionSettingsFromEnv(warn);
    REQUIRE(s.upload_retention_days == 30);
    REQUIRE(s.upload_retention_max_days == 365);
    REQUIRE(s.results_retention_days == 0);
    REQUIRE(s.sweep_seconds == 3600);
    REQUIRE(warn.str().empty());
    REQUIRE(pareto_nbd::DescribeRetentionSettings(s).find("30") != std::string::npos);
}

TEST_CASE("RetentionSettingsFromEnv honours valid values", "[retention][settings]") {
    RetentionEnv env("7", "90", "180", "120");
    std::ostringstream warn;
    const RetentionSettings s = pareto_nbd::RetentionSettingsFromEnv(warn);
    REQUIRE(s.upload_retention_days == 7);
    REQUIRE(s.upload_retention_max_days == 90);
    REQUIRE(s.results_retention_days == 180);
    REQUIRE(s.sweep_seconds == 120);
    REQUIRE(warn.str().empty());
}

TEST_CASE("RetentionSettingsFromEnv: junk falls back to the default with a warning",
          "[retention][settings]") {
    RetentionEnv env("abc", "12x", "-", "1.5");
    std::ostringstream warn;
    const RetentionSettings s = pareto_nbd::RetentionSettingsFromEnv(warn);
    REQUIRE(s.upload_retention_days == 30);
    REQUIRE(s.upload_retention_max_days == 365);
    REQUIRE(s.results_retention_days == 0);
    REQUIRE(s.sweep_seconds == 3600);
    for (const char* name : {"PARETO_UPLOAD_RETENTION_DAYS", "PARETO_UPLOAD_RETENTION_MAX_DAYS",
                             "PARETO_RESULTS_RETENTION_DAYS", "PARETO_RETENTION_SWEEP_S"}) {
        INFO(name);
        REQUIRE(warn.str().find(name) != std::string::npos);
    }
}

TEST_CASE("RetentionSettingsFromEnv clamps out-of-range values with a warning",
          "[retention][settings]") {
    SECTION("too small") {
        RetentionEnv env("0", "0", "-3", "5");
        std::ostringstream warn;
        const RetentionSettings s = pareto_nbd::RetentionSettingsFromEnv(warn);
        REQUIRE(s.upload_retention_days == 1);
        REQUIRE(s.upload_retention_max_days == 1);
        REQUIRE(s.results_retention_days == 0);
        REQUIRE(s.sweep_seconds == 60);
        REQUIRE(warn.str().find("PARETO_UPLOAD_RETENTION_DAYS") != std::string::npos);
        REQUIRE(warn.str().find("PARETO_RETENTION_SWEEP_S") != std::string::npos);
    }
    SECTION("too large") {
        RetentionEnv env("99999", "99999", "99999", "999999999");
        std::ostringstream warn;
        const RetentionSettings s = pareto_nbd::RetentionSettingsFromEnv(warn);
        REQUIRE(s.upload_retention_days == 3650);
        REQUIRE(s.upload_retention_max_days == 3650);
        REQUIRE(s.results_retention_days == 3650);
        REQUIRE(s.sweep_seconds == 86400);
        REQUIRE_FALSE(warn.str().empty());
    }
}

TEST_CASE("RetentionSettingsFromEnv lowers the default days to a smaller maximum",
          "[retention][settings]") {
    RetentionEnv env(std::nullopt, "10", std::nullopt, std::nullopt);
    std::ostringstream warn;
    const RetentionSettings s = pareto_nbd::RetentionSettingsFromEnv(warn);
    REQUIRE(s.upload_retention_max_days == 10);
    REQUIRE(s.upload_retention_days == 10);
    REQUIRE(warn.str().find("PARETO_UPLOAD_RETENTION_DAYS") != std::string::npos);
}

// ---- the per-upload choice ----

TEST_CASE("ParseUploadRetention validates the upload parameters", "[retention][params]") {
    RetentionSettings s;
    s.upload_retention_days = 30;
    s.upload_retention_max_days = 90;

    auto dflt = pareto_nbd::ParseUploadRetention("", "", s);
    REQUIRE(dflt.ok());
    REQUIRE(dflt.mode == "keep");
    REQUIRE(dflt.days == 30);

    auto keep = pareto_nbd::ParseUploadRetention("keep", "7", s);
    REQUIRE(keep.ok());
    REQUIRE(keep.mode == "keep");
    REQUIRE(keep.days == 7);
    REQUIRE(pareto_nbd::ParseUploadRetention("keep", "90", s).days == 90);
    REQUIRE(pareto_nbd::ParseUploadRetention("", "1", s).days == 1);

    auto del = pareto_nbd::ParseUploadRetention("delete", "", s);
    REQUIRE(del.ok());
    REQUIRE(del.mode == "delete");
    REQUIRE_FALSE(del.days.has_value());

    for (const char* bad : {"forever", "KEEP", " keep", "0"}) {
        INFO(bad);
        REQUIRE(pareto_nbd::ParseUploadRetention(bad, "", s).error ==
                "retention must be keep or delete");
    }
    for (const char* bad : {"0", "91", "-1", "1.5", "x", "7 ", "99999999999999999999"}) {
        INFO(bad);
        REQUIRE(pareto_nbd::ParseUploadRetention("keep", bad, s).error ==
                "retention_days must be an integer between 1 and 90");
    }
    REQUIRE(pareto_nbd::ParseUploadRetention("delete", "7", s).error ==
            "retention_days is only allowed with retention=keep");
}

// ---- DeleteJobData ----

TEST_CASE("DeleteJobData refuses queued and running jobs and reports unknown ones",
          "[retention][delete][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    for (const char* status : {"queued", "running"}) {
        INFO(status);
        const std::string key = NewKey("uploads");
        storage.Put(key, "x");
        const std::string id = InsertJob(db, cleanup, status, key);
        REQUIRE(pareto_nbd::DeleteJobData(db, storage, id) == DeleteJobOutcome::kBusy);
        REQUIRE(JobExists(db, id));
        REQUIRE(storage.Exists(key));
    }
    REQUIRE(pareto_nbd::DeleteJobData(db, storage, "00000000-0000-0000-0000-0000000000a1") ==
            DeleteJobOutcome::kNotFound);
}

TEST_CASE("DeleteJobData deletes exactly one finished job's data", "[retention][delete][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    const std::string tag = drogon::utils::getUuid();

    // Job A first saw customers shared and only-a; job B later saw shared and only-b.
    const std::string upload_a = NewKey("uploads");
    const std::string upload_b = NewKey("uploads");
    storage.Put(upload_a, "a");
    storage.Put(upload_b, "b");
    const std::string a = InsertJob(db, cleanup, "done", upload_a);
    const std::string b = InsertJob(db, cleanup, "failed", upload_b);
    AddResult(db, a, "ret-shared-" + tag);
    AddResult(db, a, "ret-only-a-" + tag);
    AddResult(db, b, "ret-shared-" + tag);
    AddResult(db, b, "ret-only-b-" + tag);
    // A's MCMC files: the saved draws and a leftover intermediate.
    const std::string draws = "mcmc/" + a + "_draws.npz";
    const std::string cohort = "mcmc/" + a + "_cohort.csv";
    storage.Put(draws, "d");
    storage.Put(cohort, "c");
    db->execSqlSync("UPDATE jobs SET mcmc_draws_path = $2 WHERE id = $1::uuid", a, draws);
    // A refit of A that reads the same upload.
    const std::string refit = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path, fit_mode, source_job_id) "
        "VALUES ($1::uuid, 'done', $2, 'mcmc', $3::uuid) RETURNING id",
        pareto_nbd::kDefaultBusinessId, upload_a, a)[0]["id"].as<std::string>();
    cleanup.Track(refit);

    REQUIRE(pareto_nbd::DeleteJobData(db, storage, a) == DeleteJobOutcome::kDeleted);

    REQUIRE_FALSE(JobExists(db, a));
    REQUIRE(Count(db, "SELECT count(*) FROM forecast_results WHERE job_id = $1::uuid", a) == 0);
    REQUIRE(Count(db, "SELECT count(*) FROM customers WHERE external_customer_id = $1",
                  "ret-only-a-" + tag) == 0);
    // B keeps both its results, and the shared customer now belongs to B.
    REQUIRE(Count(db, "SELECT count(*) FROM forecast_results WHERE job_id = $1::uuid", b) == 2);
    REQUIRE(db->execSqlSync("SELECT first_seen_job_id::text FROM customers "
                            "WHERE external_customer_id = $1",
                            "ret-shared-" + tag)[0][0]
                .as<std::string>() == b);
    REQUIRE(Count(db, "SELECT count(*) FROM customers WHERE external_customer_id = $1",
                  "ret-only-b-" + tag) == 1);
    // The refit survives, unlinked, and still has the upload it reads.
    REQUIRE(JobExists(db, refit));
    REQUIRE(db->execSqlSync("SELECT source_job_id FROM jobs WHERE id = $1::uuid", refit)[0][0]
                .isNull());
    REQUIRE(storage.Exists(upload_a));
    REQUIRE_FALSE(storage.Exists(draws));
    REQUIRE_FALSE(storage.Exists(cohort));
    REQUIRE(storage.Exists(upload_b));

    // Deleting the refit too removes the upload nobody needs any more. B is untouched.
    REQUIRE(pareto_nbd::DeleteJobData(db, storage, refit) == DeleteJobOutcome::kDeleted);
    REQUIRE_FALSE(storage.Exists(upload_a));
    REQUIRE(JobExists(db, b));
    REQUIRE(storage.Exists(upload_b));
    // A second delete of the same job: unknown now.
    REQUIRE(pareto_nbd::DeleteJobData(db, storage, a) == DeleteJobOutcome::kNotFound);
}

// ---- the sweep: file expiry ----

TEST_CASE("RunRetentionSweep deletes only due files and is idempotent", "[retention][sweep][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    RetentionSettings settings;

    const std::string k_expired = NewKey("uploads");
    const std::string k_future = NewKey("uploads");
    const std::string k_running = NewKey("uploads");
    for (const auto& k : {k_expired, k_future, k_running}) storage.Put(k, "x");
    const std::string expired = InsertJob(db, cleanup, "done", k_expired, "keep", "1");
    const std::string future = InsertJob(db, cleanup, "done", k_future, "keep", "1");
    const std::string running = InsertJob(db, cleanup, "running", k_running, "keep", "1");
    db->execSqlSync("UPDATE jobs SET files_expire_at = now() - interval '1 minute' "
                    "WHERE id = $1::uuid OR id = $2::uuid",
                    expired, running);
    db->execSqlSync("UPDATE jobs SET files_expire_at = now() + interval '1 day' WHERE id = $1::uuid",
                    future);
    AddResult(db, expired, "ret-sweep-" + expired);

    auto r = pareto_nbd::RunRetentionSweep(db, storage, settings, std::nullopt,
                                           Only({expired, future, running}));
    REQUIRE(r.ok);
    REQUIRE(r.files_released == 1);
    REQUIRE_FALSE(storage.Exists(k_expired));
    REQUIRE(FilesDeleted(db, expired));
    // The job and its results stay: only the files go.
    REQUIRE(JobExists(db, expired));
    REQUIRE(Count(db, "SELECT count(*) FROM forecast_results WHERE job_id = $1::uuid", expired) == 1);
    REQUIRE(storage.Exists(k_future));
    REQUIRE_FALSE(FilesDeleted(db, future));
    REQUIRE(storage.Exists(k_running));  // never a job still being processed
    REQUIRE_FALSE(FilesDeleted(db, running));

    // Idempotent: nothing left to do.
    auto again = pareto_nbd::RunRetentionSweep(db, storage, settings, std::nullopt,
                                               Only({expired, future, running}));
    REQUIRE(again.files_released == 0);
    REQUIRE(again.files_failed == 0);

    // With the clock two days on, the other finished job is due too.
    auto later = pareto_nbd::RunRetentionSweep(db, storage, settings, InDays(2),
                                               Only({expired, future, running}));
    REQUIRE(later.files_released == 1);
    REQUIRE_FALSE(storage.Exists(k_future));
    REQUIRE(storage.Exists(k_running));
}

TEST_CASE("RunRetentionSweep catches up on jobs finished by a worker without retention support",
          "[retention][sweep][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    RetentionSettings settings;
    // Neither row has files_expire_at (an older worker finished them).
    const std::string k_delete = NewKey("uploads");
    const std::string k_keep = NewKey("uploads");
    const std::string k_keep_new = NewKey("uploads");
    for (const auto& k : {k_delete, k_keep, k_keep_new}) storage.Put(k, "x");
    const std::string del = InsertJob(db, cleanup, "done", k_delete, "delete", "");
    const std::string keep_old = InsertJob(db, cleanup, "failed", k_keep, "keep", "2", "3 days");
    const std::string keep_new = InsertJob(db, cleanup, "done", k_keep_new, "keep", "2", "1 day");

    auto r = pareto_nbd::RunRetentionSweep(db, storage, settings, std::nullopt,
                                           Only({del, keep_old, keep_new}));
    REQUIRE(r.files_released == 2);
    REQUIRE_FALSE(storage.Exists(k_delete));
    REQUIRE_FALSE(storage.Exists(k_keep));
    REQUIRE(storage.Exists(k_keep_new));
}

TEST_CASE("Legacy jobs keep their files and results unless the operator opts in",
          "[retention][sweep][legacy][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    const std::string key = NewKey("uploads");
    storage.Put(key, "x");
    // A legacy row: default mode, no retention_days, no expiry, finished long ago.
    const std::string legacy = cleanup.Track(
        db->execSqlSync("INSERT INTO jobs (business_id, status, upload_path, completed_at) "
                        "VALUES ($1::uuid, 'done', $2, now() - interval '5 years') RETURNING id",
                        pareto_nbd::kDefaultBusinessId, key)[0]["id"]
            .as<std::string>());
    AddResult(db, legacy, "ret-legacy-" + legacy);
    REQUIRE(db->execSqlSync("SELECT retention_mode FROM jobs WHERE id = $1::uuid", legacy)[0][0]
                .as<std::string>() == "keep");

    RetentionSettings keep_forever;  // results_retention_days 0
    auto r = pareto_nbd::RunRetentionSweep(db, storage, keep_forever, InDays(365 * 50),
                                           Only({legacy}));
    REQUIRE(r.ok);
    REQUIRE(r.files_released == 0);
    REQUIRE(r.jobs_purged == 0);
    REQUIRE(storage.Exists(key));
    REQUIRE(JobExists(db, legacy));

    // The operator's results retention does apply to it.
    RetentionSettings purge;
    purge.results_retention_days = 30;
    auto p = pareto_nbd::RunRetentionSweep(db, storage, purge, std::nullopt, Only({legacy}));
    REQUIRE(p.jobs_purged == 1);
    REQUIRE_FALSE(JobExists(db, legacy));
    REQUIRE_FALSE(storage.Exists(key));
}

// ---- the sweep: whole-job purge ----

TEST_CASE("The results purge honours PARETO_RESULTS_RETENTION_DAYS and spares other jobs",
          "[retention][sweep][purge][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    const std::string tag = drogon::utils::getUuid();
    const std::string k_old = NewKey("uploads");
    const std::string k_new = NewKey("uploads");
    storage.Put(k_old, "x");
    storage.Put(k_new, "x");
    const std::string old_job = InsertJob(db, cleanup, "done", k_old, "keep", "30", "40 days");
    const std::string new_job = InsertJob(db, cleanup, "done", k_new, "keep", "30", "1 day");
    const std::string queued = InsertJob(db, cleanup, "queued", NewKey("uploads"));
    db->execSqlSync("UPDATE jobs SET created_at = now() - interval '400 days' WHERE id = $1::uuid",
                    queued);
    AddResult(db, old_job, "ret-p-shared-" + tag);  // old_job owns the shared customer
    AddResult(db, old_job, "ret-p-old-" + tag);
    AddResult(db, new_job, "ret-p-shared-" + tag);
    const auto ids = std::vector<std::string>{old_job, new_job, queued};

    SECTION("0 days never purges, whatever the clock") {
        RetentionSettings s;
        s.results_retention_days = 0;
        auto r = pareto_nbd::RunRetentionSweep(db, storage, s, InDays(365 * 20), Only(ids));
        REQUIRE(r.jobs_purged == 0);
        REQUIRE(JobExists(db, old_job));
        REQUIRE(JobExists(db, new_job));
        REQUIRE(JobExists(db, queued));
    }
    SECTION("30 days purges only the job that finished 40 days ago") {
        RetentionSettings s;
        s.results_retention_days = 30;
        auto r = pareto_nbd::RunRetentionSweep(db, storage, s, std::nullopt, Only(ids));
        REQUIRE(r.ok);
        REQUIRE(r.jobs_purged == 1);
        REQUIRE_FALSE(JobExists(db, old_job));
        REQUIRE_FALSE(storage.Exists(k_old));
        REQUIRE(Count(db, "SELECT count(*) FROM customers WHERE external_customer_id = $1",
                      "ret-p-old-" + tag) == 0);
        // The newer job keeps its result and the customer it shared.
        REQUIRE(JobExists(db, new_job));
        REQUIRE(Count(db, "SELECT count(*) FROM forecast_results WHERE job_id = $1::uuid",
                      new_job) == 1);
        REQUIRE(db->execSqlSync("SELECT first_seen_job_id::text FROM customers "
                                "WHERE external_customer_id = $1",
                                "ret-p-shared-" + tag)[0][0]
                    .as<std::string>() == new_job);
        REQUIRE(JobExists(db, queued));  // never a job that has not finished
        // Idempotent.
        REQUIRE(pareto_nbd::RunRetentionSweep(db, storage, s, std::nullopt, Only(ids))
                    .jobs_purged == 0);
    }
}

// ---- review fixes: stuck files, bounded sweeps, all-or-nothing deletion ----

namespace {
// An upload key that cannot be removed: a directory (LocalDiskStorage::Remove never removes one).
struct StuckUpload {
    pareto_nbd::LocalDiskStorage& storage;
    std::string key;
    StuckUpload(pareto_nbd::LocalDiskStorage& st) : storage(st), key("stuck_" + drogon::utils::getUuid()) {
        storage.Put(key + "/inner.csv", "x");
    }
    ~StuckUpload() {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(kRoot) / key, ec);
    }
};
}  // namespace

TEST_CASE("A job whose files cannot be removed is retried later, not first in every sweep",
          "[retention][sweep][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    StuckUpload stuck(storage);
    const std::string id = InsertJob(db, cleanup, "done", stuck.key, "keep", "1");
    db->execSqlSync("UPDATE jobs SET files_expire_at = now() - interval '1 minute' WHERE id = $1::uuid", id);

    auto r = pareto_nbd::RunRetentionSweep(db, storage, RetentionSettings{}, std::nullopt, Only({id}));
    REQUIRE(r.files_released == 0);
    REQUIRE(r.files_failed == 1);
    REQUIRE_FALSE(FilesDeleted(db, id));  // un-marked again: the sweep will retry
    // Pushed back about an hour, so it no longer heads the batch.
    REQUIRE(Count(db,
                  "SELECT count(*) FROM jobs WHERE id = $1::uuid AND "
                  "files_expire_at > now() + interval '50 minutes'",
                  id) == 1);
    auto again = pareto_nbd::RunRetentionSweep(db, storage, RetentionSettings{}, std::nullopt, Only({id}));
    REQUIRE(again.files_failed == 0);
    REQUIRE(again.files_released == 0);
    // Once the hour has passed it is tried again.
    auto later = pareto_nbd::RunRetentionSweep(db, storage, RetentionSettings{}, InDays(1), Only({id}));
    REQUIRE(later.files_failed == 1);
}

TEST_CASE("ReleaseJobFiles reports nothing-to-do separately from a failure", "[retention][sweep][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    const std::string key = NewKey("uploads");
    storage.Put(key, "x");
    const std::string id = InsertJob(db, cleanup, "done", key, "keep", "1");
    REQUIRE(pareto_nbd::ReleaseJobFiles(db, storage, id) == pareto_nbd::ReleaseOutcome::kReleased);
    REQUIRE(pareto_nbd::ReleaseJobFiles(db, storage, id) == pareto_nbd::ReleaseOutcome::kNothingToDo);
    REQUIRE(pareto_nbd::ReleaseJobFiles(db, storage, "00000000-0000-0000-0000-0000000000a2") ==
            pareto_nbd::ReleaseOutcome::kNothingToDo);
    const std::string running = InsertJob(db, cleanup, "running", NewKey("uploads"), "keep", "1");
    REQUIRE(pareto_nbd::ReleaseJobFiles(db, storage, running) == pareto_nbd::ReleaseOutcome::kNothingToDo);
}

TEST_CASE("Two jobs sharing an upload: the shared file goes with the last one released",
          "[retention][sweep][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    const std::string key = NewKey("uploads");
    storage.Put(key, "x");
    const std::string source = InsertJob(db, cleanup, "done", key, "keep", "1");
    const std::string refit = InsertJob(db, cleanup, "done", key, "keep", "1");
    REQUIRE(pareto_nbd::ReleaseJobFiles(db, storage, source) == pareto_nbd::ReleaseOutcome::kReleased);
    REQUIRE(storage.Exists(key));  // the refit still needs it
    REQUIRE(pareto_nbd::ReleaseJobFiles(db, storage, refit) == pareto_nbd::ReleaseOutcome::kReleased);
    REQUIRE_FALSE(storage.Exists(key));
}

TEST_CASE("RunRetentionSweep stops when asked and when its time budget is spent",
          "[retention][sweep][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    const std::string key = NewKey("uploads");
    storage.Put(key, "x");
    const std::string id = InsertJob(db, cleanup, "done", key, "keep", "1");
    db->execSqlSync("UPDATE jobs SET files_expire_at = now() - interval '1 minute' WHERE id = $1::uuid", id);

    std::atomic<bool> stop{true};
    auto opts = Only({id});
    opts.stop = &stop;
    REQUIRE(pareto_nbd::RunRetentionSweep(db, storage, RetentionSettings{}, std::nullopt, opts)
                .files_released == 0);
    REQUIRE(storage.Exists(key));

    auto budget = Only({id});
    budget.time_budget = std::chrono::seconds(0);
    REQUIRE(pareto_nbd::RunRetentionSweep(db, storage, RetentionSettings{}, std::nullopt, budget)
                .files_released == 0);
    REQUIRE(storage.Exists(key));

    // Not stopped, with time: it carries on and does the job.
    REQUIRE(pareto_nbd::RunRetentionSweep(db, storage, RetentionSettings{}, std::nullopt, Only({id}))
                .files_released == 1);
}

TEST_CASE("DeleteJobData deletes nothing when a file cannot be removed", "[retention][delete][db]") {
    auto db = Db();
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::test::ScopedJobCleanup cleanup(db, kRoot);
    pareto_nbd::LocalDiskStorage storage(kRoot);
    StuckUpload stuck(storage);
    const std::string id = InsertJob(db, cleanup, "done", stuck.key, "keep", "1");
    AddResult(db, id, "ret-stuck-" + id);

    REQUIRE_THROWS(pareto_nbd::DeleteJobData(db, storage, id));
    // Rolled back: the job and its results are still there, so the user can try again.
    REQUIRE(JobExists(db, id));
    REQUIRE(Count(db, "SELECT count(*) FROM forecast_results WHERE job_id = $1::uuid", id) == 1);
}
