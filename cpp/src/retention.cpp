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

bool ReleaseJobFiles(drogon::orm::DbClientPtr db, UploadStorage& storage,
                     const std::string& job_id) noexcept {
    try {
        auto rows = db->execSqlSync(
            "SELECT upload_path, COALESCE(mcmc_draws_path, '') AS draws FROM jobs "
            "WHERE id = $1::uuid AND status IN ('done','failed') AND files_deleted_at IS NULL",
            job_id);
        if (rows.empty()) return false;
        const JobFiles files{job_id, rows[0]["upload_path"].as<std::string>(),
                             rows[0]["draws"].as<std::string>()};
        if (!RemoveJobFiles(db, storage, files)) return false;  // logged, the sweep retries
        db->execSqlSync(
            "UPDATE jobs SET files_deleted_at = now(), mcmc_draws_path = NULL "
            "WHERE id = $1::uuid AND files_deleted_at IS NULL",
            job_id);
        return true;
    } catch (const std::exception& e) {
        LogLine("retention: could not delete the files of job " + job_id + ": " + e.what());
    } catch (...) {
        LogLine("retention: could not delete the files of job " + job_id);
    }
    return false;
}

DeleteJobOutcome DeleteJobData(drogon::orm::DbClientPtr db, UploadStorage& storage,
                               const std::string& job_id) {
    std::vector<JobFiles> files;
    DeleteJobOutcome outcome = DeleteJobOutcome::kDeleted;
    {
        auto trans = db->newTransaction();
        auto committed = std::make_shared<std::promise<bool>>();
        auto commit_result = committed->get_future();
        trans->setCommitCallback([committed](bool ok) {
            try {
                committed->set_value(ok);
            } catch (...) {
            }
        });
        try {
            // The row lock makes the status check and the deletion one decision: a worker's
            // claim (queued -> running) waits for this transaction, then finds no row.
            auto rows = trans->execSqlSync(
                "SELECT status FROM jobs WHERE id = $1::uuid FOR UPDATE", job_id);
            if (rows.empty()) {
                outcome = DeleteJobOutcome::kNotFound;
            } else {
                const std::string status = rows[0]["status"].as<std::string>();
                if (status == "queued" || status == "running") {
                    outcome = DeleteJobOutcome::kBusy;
                } else {
                    files = DeleteJobRows(*trans, {job_id});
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
    }
    for (const auto& f : files) {
        if (!RemoveJobFiles(db, storage, f)) {
            LogLine("retention: job " + f.job_id +
                    " was deleted but some of its files could not be removed");
        }
    }
    return DeleteJobOutcome::kDeleted;
}

RetentionSweepResult RunRetentionSweep(
    drogon::orm::DbClientPtr db, UploadStorage& storage, const RetentionSettings& settings,
    std::optional<std::chrono::system_clock::time_point> now_override,
    const RetentionSweepOptions& options) {
    RetentionSweepResult result;
    const std::string now = NowParam(now_override);
    const std::string only = UuidArray(options.only_job_ids);
    const auto limit = static_cast<int64_t>(options.batch_limit);

    // (1) Files that are due. files_expire_at is written when the job ends. A job finished by a
    // worker without retention support has none, so it is computed here the same way.
    try {
        auto due = db->execSqlSync(
            std::string("SELECT id::text AS id FROM jobs "
                        "WHERE status IN ('done','failed') AND files_deleted_at IS NULL "
                        "AND (retention_mode = 'delete' OR COALESCE(files_expire_at, "
                        "     completed_at + retention_days * interval '1 day') < ") +
                kNowSql +
                ") AND (cardinality($2::uuid[]) = 0 OR id = ANY($2::uuid[])) "
                "ORDER BY id LIMIT $3::bigint",
            now, only, limit);
        for (const auto& r : due) {
            if (ReleaseJobFiles(db, storage, r["id"].as<std::string>())) {
                ++result.files_released;
            } else {
                ++result.files_failed;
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
