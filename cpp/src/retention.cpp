#include "pareto_nbd/retention.hpp"

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "pareto_nbd/worker.hpp"  // LogLine

namespace pareto_nbd {
namespace {

// A file still there after Remove is retried this often, this far apart (on Windows a reader
// that just closed the file, or a killed MCMC child, can hold it for a moment).
constexpr int kRemoveTries = 3;
constexpr std::chrono::milliseconds kRemoveRetryDelay{100};

// Reads one whole-number setting. Unset/empty: `def`, silently. Not a whole decimal number: `def`
// with a warning. Outside [lo, hi]: clamped, with a warning.
int IntSetting(const char* name, int def, int lo, int hi, std::ostream& warn) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return def;
    const char* end = raw + std::strlen(raw);
    long long v = 0;
    auto [ptr, ec] = std::from_chars(raw, end, v);
    if (ptr != end || (ec != std::errc() && ec != std::errc::result_out_of_range)) {
        warn << "retention: warning: " << name << "='" << raw
             << "' is not a whole number; using the default of " << def << "\n";
        return def;
    }
    if (ec == std::errc::result_out_of_range) v = raw[0] == '-' ? lo - 1LL : hi + 1LL;
    if (v < lo || v > hi) {
        const int used = static_cast<int>(v < lo ? lo : hi);
        warn << "retention: warning: " << name << "='" << raw << "' is outside " << lo << ".."
             << hi << "; using " << used << "\n";
        return used;
    }
    return static_cast<int>(v);
}

// A Postgres uuid[] literal of ids ("{}" when empty). Ids reach the database through a ::uuid[]
// cast, so a malformed id is a database error, never SQL.
std::string UuidArray(const std::vector<std::string>& ids) {
    std::string out = "{";
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i > 0) out += ',';
        out += ids[i];
    }
    return out + "}";
}

std::vector<std::string> FileKeys(const JobFiles& f) {
    std::vector<std::string> keys = {"mcmc/" + f.job_id + "_cohort.csv",
                                     "mcmc/" + f.job_id + "_fit.json",
                                     "mcmc/" + f.job_id + "_draws.npz"};
    if (!f.draws_path.empty() && f.draws_path != keys[2]) keys.push_back(f.draws_path);
    return keys;
}

// Remove, then check, a few times. True when the key is gone (or was never there).
bool RemoveKey(UploadStorage& storage, const std::string& key) {
    for (int attempt = 1; attempt <= kRemoveTries; ++attempt) {
        try {
            storage.Remove(key);
            if (!storage.Exists(key)) return true;
        } catch (const std::exception& e) {
            LogLine("retention: could not remove '" + key + "': " + e.what());
        }
        if (attempt < kRemoveTries) std::this_thread::sleep_for(kRemoveRetryDelay);
    }
    return false;
}

// "" for the database clock, else the override as epoch seconds (bound as text, so one
// parameter serves both cases: COALESCE(to_timestamp(NULLIF($n, '')::float8), now())).
std::string NowParam(const std::optional<std::chrono::system_clock::time_point>& now_override) {
    if (!now_override) return "";
    const double secs =
        std::chrono::duration<double>(now_override->time_since_epoch()).count();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6f", secs);
    return buf;
}
constexpr const char* kNowSql = "COALESCE(to_timestamp(NULLIF($1, '')::float8), now())";

}  // namespace

RetentionSettings RetentionSettingsFromEnv(std::ostream& warn) {
    RetentionSettings s;
    s.upload_retention_days = IntSetting("PARETO_UPLOAD_RETENTION_DAYS",
                                         kDefaultUploadRetentionDays, 1, kMaxRetentionDays, warn);
    s.upload_retention_max_days =
        IntSetting("PARETO_UPLOAD_RETENTION_MAX_DAYS", kDefaultUploadRetentionMaxDays, 1,
                   kMaxRetentionDays, warn);
    if (s.upload_retention_days > s.upload_retention_max_days) {
        warn << "retention: warning: PARETO_UPLOAD_RETENTION_DAYS (" << s.upload_retention_days
             << ") is above PARETO_UPLOAD_RETENTION_MAX_DAYS (" << s.upload_retention_max_days
             << "); using " << s.upload_retention_max_days << "\n";
        s.upload_retention_days = s.upload_retention_max_days;
    }
    s.results_retention_days =
        IntSetting("PARETO_RESULTS_RETENTION_DAYS", 0, 0, kMaxRetentionDays, warn);
    s.sweep_seconds = IntSetting("PARETO_RETENTION_SWEEP_S", kDefaultRetentionSweepSeconds,
                                 kMinRetentionSweepSeconds, kMaxRetentionSweepSeconds, warn);
    return s;
}

std::string DescribeRetentionSettings(const RetentionSettings& s) {
    std::ostringstream out;
    out << "uploads kept " << s.upload_retention_days
        << " days by default (users may choose 1-" << s.upload_retention_max_days
        << " days, or deletion right after the forecast), results ";
    if (s.results_retention_days > 0) {
        out << "deleted " << s.results_retention_days << " days after the job finished";
    } else {
        out << "kept until the job is deleted";
    }
    out << ", retention sweep every " << s.sweep_seconds << " s";
    return out.str();
}

UploadRetention ParseUploadRetention(std::string_view retention, std::string_view retention_days,
                                     const RetentionSettings& settings) {
    UploadRetention out;
    if (!retention.empty() && retention != "keep" && retention != "delete") {
        out.error = "retention must be keep or delete";
        return out;
    }
    out.mode = retention.empty() ? "keep" : std::string(retention);
    if (out.mode == "delete") {
        if (!retention_days.empty()) {
            out.error = "retention_days is only allowed with retention=keep";
        }
        return out;
    }
    if (retention_days.empty()) {
        out.days = settings.upload_retention_days;
        return out;
    }
    int v = 0;
    const char* first = retention_days.data();
    const char* last = first + retention_days.size();
    auto [ptr, ec] = std::from_chars(first, last, v);
    const bool digits_only = retention_days.find_first_not_of("0123456789") == std::string_view::npos;
    if (!digits_only || ec != std::errc() || ptr != last || v < 1 ||
        v > settings.upload_retention_max_days) {
        out.error = "retention_days must be an integer between 1 and " +
                    std::to_string(settings.upload_retention_max_days);
        return out;
    }
    out.days = v;
    return out;
}

std::string FilesExpireAtSql(const std::string& at) {
    return "CASE WHEN retention_mode = 'delete' THEN " + at + " ELSE " + at +
           " + retention_days * interval '1 day' END";
}

std::vector<JobFiles> DeleteJobRows(drogon::orm::DbClient& db,
                                    const std::vector<std::string>& job_ids) {
    std::vector<JobFiles> files;
    if (job_ids.empty()) return files;
    const std::string ids = UuidArray(job_ids);
    // The files first (the rows are gone afterwards). FOR UPDATE: nobody changes these rows
    // (a refit insert reading one, a worker's claim) until this deletion commits.
    for (const auto& r : db.execSqlSync(
             "SELECT id::text AS id, upload_path, COALESCE(mcmc_draws_path, '') AS draws "
             "FROM jobs WHERE id = ANY($1::uuid[]) ORDER BY id FOR UPDATE",
             ids)) {
        files.push_back({r["id"].as<std::string>(), r["upload_path"].as<std::string>(),
                         r["draws"].as<std::string>()});
    }
    // Lock order jobs -> customers -> forecast_results, the order the worker's result transaction
    // takes (db/schema.sql): the customers these jobs first saw are locked, in id order, before
    // anything else is changed, so a worker finishing another job that shares customers waits
    // instead of deadlocking with this deletion.
    db.execSqlSync(
        "SELECT id FROM customers WHERE first_seen_job_id = ANY($1::uuid[]) ORDER BY id "
        "FOR UPDATE",
        ids);
    db.execSqlSync("DELETE FROM forecast_results WHERE job_id = ANY($1::uuid[])", ids);
    // A customer these jobs first saw that another job's results still reference is handed to
    // the oldest such job instead of being deleted (its own results were deleted just above, so
    // every result row left belongs to another job). Both lookups go through indexes
    // (customers_first_seen_job_id_idx, forecast_results_customer_id_idx).
    db.execSqlSync(
        "UPDATE customers c SET first_seen_job_id = o.job_id "
        "FROM (SELECT DISTINCT ON (fr.customer_id) fr.customer_id, fr.job_id "
        "      FROM forecast_results fr "
        "      WHERE fr.customer_id IN (SELECT id FROM customers "
        "                               WHERE first_seen_job_id = ANY($1::uuid[])) "
        "      ORDER BY fr.customer_id, fr.created_at, fr.job_id) o "
        "WHERE c.id = o.customer_id AND c.first_seen_job_id = ANY($1::uuid[])",
        ids);
    db.execSqlSync("DELETE FROM customers WHERE first_seen_job_id = ANY($1::uuid[])", ids);
    // A refit of a deleted job outlives it (it has its own results): only the link goes.
    db.execSqlSync(
        "UPDATE jobs SET source_job_id = NULL "
        "WHERE source_job_id = ANY($1::uuid[]) AND NOT (id = ANY($1::uuid[]))",
        ids);
    db.execSqlSync("DELETE FROM jobs WHERE id = ANY($1::uuid[])", ids);
    return files;
}

bool RemoveJobFiles(drogon::orm::DbClientPtr db, UploadStorage& storage,
                    const JobFiles& files) {
    try {
        bool all_gone = true;
        for (const auto& key : FileKeys(files)) {
            if (!RemoveKey(storage, key)) {
                LogLine("retention: job " + files.job_id + ": could not delete '" + key + "'");
                all_gone = false;
            }
        }
        if (!files.upload_path.empty()) {
            // A refit reads its source's upload: the file stays while any other job whose files
            // are not deleted still points at it (that job deletes it when its own time comes).
            const bool shared =
                db->execSqlSync("SELECT EXISTS (SELECT 1 FROM jobs WHERE upload_path = $1 "
                                "AND id <> $2::uuid AND files_deleted_at IS NULL) AS shared",
                                files.upload_path, files.job_id)[0]["shared"]
                    .as<bool>();
            if (!shared && !RemoveKey(storage, files.upload_path)) {
                LogLine("retention: job " + files.job_id + ": could not delete its upload '" +
                        files.upload_path + "'");
                all_gone = false;
            }
        }
        return all_gone;
    } catch (const std::exception& e) {
        LogLine("retention: job " + files.job_id + ": file deletion failed: " + e.what());
    } catch (...) {
        LogLine("retention: job " + files.job_id + ": file deletion failed");
    }
    return false;
}

ReleaseOutcome ReleaseJobFiles(drogon::orm::DbClientPtr db, UploadStorage& storage,
                               const std::string& job_id) noexcept {
    bool marked = false;
    try {
        // Mark first, then remove. Two jobs sharing an upload (a source and its refit) released at
        // the same moment each mark themselves before looking at the other, so whichever checks
        // last sees the other as released and removes the shared file: it cannot be skipped by
        // both. A refit starting now sees files_deleted_at and is refused.
        auto rows = db->execSqlSync(
            "UPDATE jobs SET files_deleted_at = now() "
            "WHERE id = $1::uuid AND status IN ('done','failed') AND files_deleted_at IS NULL "
            "RETURNING upload_path, COALESCE(mcmc_draws_path, '') AS draws",
            job_id);
        if (rows.empty()) return ReleaseOutcome::kNothingToDo;
        marked = true;
        const JobFiles files{job_id, rows[0]["upload_path"].as<std::string>(),
                             rows[0]["draws"].as<std::string>()};
        if (RemoveJobFiles(db, storage, files)) {
            db->execSqlSync("UPDATE jobs SET mcmc_draws_path = NULL WHERE id = $1::uuid", job_id);
            return ReleaseOutcome::kReleased;
        }
        // Something is still there (logged). Un-mark, and push the job back an hour so a job
        // whose files cannot be removed does not keep the head of every sweep's batch.
    } catch (const std::exception& e) {
        LogLine("retention: could not delete the files of job " + job_id + ": " + e.what());
    } catch (...) {
        LogLine("retention: could not delete the files of job " + job_id);
    }
    if (marked) {
        try {
            db->execSqlSync(
                "UPDATE jobs SET files_deleted_at = NULL, "
                "files_expire_at = now() + interval '1 hour' WHERE id = $1::uuid",
                job_id);
        } catch (...) {
            LogLine("retention: could not clear files_deleted_at of job " + job_id);
        }
    }
    return ReleaseOutcome::kFailed;
}

namespace {

DeleteJobOutcome DeleteJobDataOnce(drogon::orm::DbClientPtr db, UploadStorage& storage,
                                   const std::string& job_id) {
    auto trans = db->newTransaction();
    auto committed = std::make_shared<std::promise<bool>>();
    auto commit_result = committed->get_future();
    trans->setCommitCallback([committed](bool ok) {
        try {
            committed->set_value(ok);
        } catch (...) {
        }
    });
    DeleteJobOutcome outcome = DeleteJobOutcome::kDeleted;
    try {
        // The row lock makes the status check and the deletion one decision: a worker's
        // claim (queued -> running) waits for this transaction, then finds no row.
        auto rows = trans->execSqlSync("SELECT status FROM jobs WHERE id = $1::uuid FOR UPDATE",
                                       job_id);
        if (rows.empty()) {
            outcome = DeleteJobOutcome::kNotFound;
        } else {
            const std::string status = rows[0]["status"].as<std::string>();
            if (status == "queued" || status == "running") {
                outcome = DeleteJobOutcome::kBusy;
            } else {
                const std::vector<JobFiles> files = DeleteJobRows(*trans, {job_id});
                // The files go BEFORE the commit. The other order lets a file that cannot be
                // removed outlive its (already deleted) job row, where nothing would ever look
                // for it again; this way a file problem rolls the deletion back and the job is
                // still there to retry.
                for (const auto& f : files) {
                    // Through the transaction: it holds the pool's connection (a pool of one would
                    // otherwise deadlock on the shared-upload check inside RemoveJobFiles).
                    if (!RemoveJobFiles(trans, storage, f)) {
                        throw std::runtime_error("could not remove all files of job " + f.job_id +
                                                 "; nothing was deleted");
                    }
                }
            }
        }
    } catch (...) {
        trans->rollback();
        throw;
    }
    if (outcome != DeleteJobOutcome::kDeleted) {
        trans->rollback();
        return outcome;
    }
    trans.reset();  // the last reference: Drogon sends COMMIT now
    if (commit_result.wait_for(std::chrono::minutes(1)) != std::future_status::ready ||
        !commit_result.get()) {
        throw std::runtime_error("could not commit the deletion of job " + job_id);
    }
    return DeleteJobOutcome::kDeleted;
}

}  // namespace

DeleteJobOutcome DeleteJobData(drogon::orm::DbClientPtr db, UploadStorage& storage,
                               const std::string& job_id) {
    // A deadlock or serialization failure aborts one transaction cleanly; the deletion is
    // idempotent, so it is simply tried again.
    constexpr int kAttempts = 3;
    for (int attempt = 1;; ++attempt) {
        try {
            return DeleteJobDataOnce(db, storage, job_id);
        } catch (const std::exception& e) {
            if (attempt >= kAttempts) throw;
            LogLine("retention: deleting job " + job_id + " failed (" + e.what() +
                    "), trying again");
            std::this_thread::sleep_for(std::chrono::milliseconds(100 * attempt));
        }
    }
}

RetentionSweepResult RunRetentionSweep(
    drogon::orm::DbClientPtr db, UploadStorage& storage, const RetentionSettings& settings,
    std::optional<std::chrono::system_clock::time_point> now_override,
    const RetentionSweepOptions& options) {
    RetentionSweepResult result;
    const std::string now = NowParam(now_override);
    const std::string only = UuidArray(options.only_job_ids);
    const auto limit = static_cast<int64_t>(options.batch_limit);
    // A sweep shares the reaper thread with the lease and requeue sweeps, so it ends by itself
    // when its time is up or the worker is stopping; the next sweep carries on.
    const auto deadline = std::chrono::steady_clock::now() + options.time_budget;
    const auto out_of_time = [&] {
        return (options.stop != nullptr && options.stop->load()) ||
               std::chrono::steady_clock::now() >= deadline;
    };

    // (1) Files that are due, most overdue first. files_expire_at is written when the job ends
    // (and pushed back an hour when a removal failed). A job finished by a worker without
    // retention support has none, so it is computed here the same way; a keep job without
    // retention_days (a legacy row) is never due.
    try {
        auto due = db->execSqlSync(
            std::string("SELECT id::text AS id FROM ("
                        "  SELECT id, COALESCE(files_expire_at, COALESCE(completed_at, created_at) + "
                        "    CASE WHEN retention_mode = 'delete' THEN interval '0' "
                        "         ELSE retention_days * interval '1 day' END) AS due_at "
                        "  FROM jobs WHERE status IN ('done','failed') AND files_deleted_at IS NULL "
                        "  AND (cardinality($2::uuid[]) = 0 OR id = ANY($2::uuid[]))) s "
                        "WHERE due_at < ") +
                kNowSql + " ORDER BY due_at, id LIMIT $3::bigint",
            now, only, limit);
        for (const auto& r : due) {
            if (out_of_time()) break;
            switch (ReleaseJobFiles(db, storage, r["id"].as<std::string>())) {
                case ReleaseOutcome::kReleased: ++result.files_released; break;
                case ReleaseOutcome::kFailed: ++result.files_failed; break;
                case ReleaseOutcome::kNothingToDo: break;  // another sweep or a user got there
            }
        }
    } catch (const std::exception& e) {
        result.ok = false;
        LogLine(std::string("retention: file sweep failed (continuing): ") + e.what());
    } catch (...) {
        result.ok = false;
        LogLine("retention: file sweep failed (continuing)");
    }

    // (2) The whole-job purge, only when the operator asked for one.
    if (settings.results_retention_days > 0) {
        try {
            auto old = db->execSqlSync(
                std::string("SELECT id::text AS id FROM jobs "
                            "WHERE status IN ('done','failed') "
                            "AND COALESCE(completed_at, created_at) < ") +
                    kNowSql +
                    " - $4::int * interval '1 day' "
                    "AND (cardinality($2::uuid[]) = 0 OR id = ANY($2::uuid[])) "
                    "ORDER BY COALESCE(completed_at, created_at), id LIMIT $3::bigint",
                now, only, limit, settings.results_retention_days);
            for (const auto& r : old) {
                if (out_of_time()) break;
                const std::string id = r["id"].as<std::string>();
                try {
                    if (DeleteJobData(db, storage, id) == DeleteJobOutcome::kDeleted) {
                        ++result.jobs_purged;
                    }
                } catch (const std::exception& e) {
                    ++result.purge_failed;
                    LogLine("retention: could not purge job " + id + ": " + e.what());
                }
            }
        } catch (const std::exception& e) {
            result.ok = false;
            LogLine(std::string("retention: purge failed (continuing): ") + e.what());
        } catch (...) {
            result.ok = false;
            LogLine("retention: purge failed (continuing)");
        }
    }
    return result;
}

}  // namespace pareto_nbd
