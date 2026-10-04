#pragma once
#include <atomic>
#include <chrono>
#include <drogon/orm/DbClient.h>

#include <chrono>
#include <cstddef>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "pareto_nbd/storage.hpp"

namespace pareto_nbd {

// ---------------------------------------------------------------------------------------------
// Data retention (ops hardening 2, Task 3). At upload the user chooses what happens to the data
// they sent: retention=keep keeps the upload (and the job's MCMC files) for retention_days days
// after the job finishes, retention=delete deletes them as soon as the job finishes. Either way
// the forecast results stay until the job is deleted, by the user (DELETE /jobs/{id}) or by the
// operator's optional whole-job purge (PARETO_RESULTS_RETENTION_DAYS). The worker deletes the
// files of a 'delete' job right after its done/failed flip, and its reaper thread runs
// RunRetentionSweep every PARETO_RETENTION_SWEEP_S for everything else (expired 'keep' files, a
// failed immediate deletion, the purge).
// ---------------------------------------------------------------------------------------------

inline constexpr int kDefaultUploadRetentionDays = 30;
inline constexpr int kDefaultUploadRetentionMaxDays = 365;
// The largest number of days any retention setting accepts (about ten years).
inline constexpr int kMaxRetentionDays = 3650;
inline constexpr int kDefaultRetentionSweepSeconds = 3600;
inline constexpr int kMinRetentionSweepSeconds = 60;
inline constexpr int kMaxRetentionSweepSeconds = 86400;
// At most this many jobs per sweep phase (file expiry, purge).
inline constexpr size_t kRetentionSweepBatch = 500;

// The server's retention settings (environment, see RetentionSettingsFromEnv).
struct RetentionSettings {
    // Days a 'keep' upload is kept when the request names no retention_days.
    int upload_retention_days = kDefaultUploadRetentionDays;
    // The most days a user may ask for (retention_days above it is a 400). Never below
    // upload_retention_days.
    int upload_retention_max_days = kDefaultUploadRetentionMaxDays;
    // 0: results are kept until the user deletes the job. N > 0: a done or failed job is deleted
    // entirely (results, rows, files) N days after it finished.
    int results_retention_days = 0;
    // Seconds between two retention sweeps in the worker's reaper thread.
    int sweep_seconds = kDefaultRetentionSweepSeconds;
};

// Reads the four settings:
//   PARETO_UPLOAD_RETENTION_DAYS      default 30, 1..kMaxRetentionDays
//   PARETO_UPLOAD_RETENTION_MAX_DAYS  default 365, 1..kMaxRetentionDays, and when it is below the
//                                     default days, the default days are lowered to it
//   PARETO_RESULTS_RETENTION_DAYS     default 0 (keep forever), 0..kMaxRetentionDays
//   PARETO_RETENTION_SWEEP_S          default 3600, kMinRetentionSweepSeconds..
//                                     kMaxRetentionSweepSeconds
// Unset or empty means the default. A value that is not a whole decimal number falls back to the
// default, and a number outside its range is clamped into it; both write one warning line naming
// the variable and the value used to `warn`, as does lowering the default to the maximum.
RetentionSettings RetentionSettingsFromEnv(std::ostream& warn);

// One line for the start-up log, e.g. "uploads kept 30 days by default (users may choose 1-365
// days or deletion right after the forecast), results kept until deleted, sweep every 3600 s".
std::string DescribeRetentionSettings(const RetentionSettings& settings);

// The retention a POST /uploads request asked for. ok() when valid: mode "keep" with days set,
// or mode "delete" with no days. Otherwise `error` is the 400 message.
struct UploadRetention {
    std::string mode = "keep";
    std::optional<int> days;
    std::string error;
    bool ok() const { return error.empty(); }
};
// `retention` and `retention_days` are the raw query parameters ("" when absent). retention is
// "keep" (the default) or "delete", else "retention must be keep or delete". retention_days is
// only accepted with keep (with delete: "retention_days is only allowed with retention=keep") and
// must be a whole number in 1..settings.upload_retention_max_days, else "retention_days must be
// an integer between 1 and <max>". Without it, keep uses settings.upload_retention_days.
UploadRetention ParseUploadRetention(std::string_view retention, std::string_view retention_days,
                                     const RetentionSettings& settings);

// SQL for the files_expire_at of a jobs row finishing at the SQL timestamp expression `at`:
// `at` itself for a 'delete' job, `at` + retention_days days for a 'keep' job, NULL (never) for a
// 'keep' job without retention_days (a legacy row). Used by every statement that ends a job, in
// the same UPDATE as the status flip.
std::string FilesExpireAtSql(const std::string& at);

// The storage keys a job may own: its upload, its saved draws, and the MCMC intermediates
// mcmc/<id>_cohort.csv, mcmc/<id>_fit.json, mcmc/<id>_draws.npz.
struct JobFiles {
    std::string job_id;
    std::string upload_path;
    std::string draws_path;  // "" when none
};

// Deletes the database rows of job_ids, without looking at their status, through `db` (a client,
// or a transaction to make it atomic), in foreign-key-safe order: their forecast_results; the
// customers they first created, except that a customer another job's results still reference is
// kept and re-pointed (first_seen_job_id) at the oldest such job; source_job_id of any other job
// pointing at one of them is set to NULL (a refit outlives its source); then the job rows.
// Returns the files of the jobs that existed (for RemoveJobFiles once the deletion is committed).
// Throws on a database error.
std::vector<JobFiles> DeleteJobRows(drogon::orm::DbClient& db,
                                    const std::vector<std::string>& job_ids);

// Removes `files` from storage, best effort, retrying a file that is still there a few times.
// The upload is left alone while another job whose files are not deleted still references the
// same upload_path (a refit reads its source's upload). Returns true when nothing this job owns
// is left. Never throws (a storage or database error is logged and reported as false).
bool RemoveJobFiles(drogon::orm::DbClientPtr db, UploadStorage& storage, const JobFiles& files);

// What ReleaseJobFiles did.
enum class ReleaseOutcome {
    kReleased,     // the files were deleted now
    kNothingToDo,  // unknown job, not finished, or already released (by another sweep or a user)
    kFailed        // a file could not be removed or the database failed (logged; retried later)
};
// Deletes the files of one finished (done or failed) job whose files are not deleted yet and
// records it: files_deleted_at = now(), mcmc_draws_path = NULL. The job row and its results stay.
// files_deleted_at is set BEFORE the files are removed (see the .cpp for why); when a file cannot
// be removed it is cleared again and files_expire_at is pushed an hour back, so a stuck job does
// not keep the head of every sweep. Never throws.
ReleaseOutcome ReleaseJobFiles(drogon::orm::DbClientPtr db, UploadStorage& storage,
                               const std::string& job_id) noexcept;

enum class DeleteJobOutcome { kDeleted, kNotFound, kBusy };
// Deletes everything of one job: refuses (kBusy, nothing changed) while it is queued or running,
// kNotFound for an unknown id, else deletes its rows with DeleteJobRows and its files with
// RemoveJobFiles in ONE transaction (the job row is locked first). The files go before the commit:
// a file that cannot be removed rolls the deletion back (an exception), so a deleted job never
// leaves files behind. A failed attempt (deadlock, file problem) is retried twice. Throws when
// all attempts fail (nothing deleted).
DeleteJobOutcome DeleteJobData(drogon::orm::DbClientPtr db, UploadStorage& storage,
                               const std::string& job_id);

struct RetentionSweepOptions {
    // Test seam: when non-empty only these jobs are candidates, so a test never touches rows it
    // did not create in a shared database.
    std::vector<std::string> only_job_ids;
    size_t batch_limit = kRetentionSweepBatch;
    // The sweep stops starting new jobs once `stop` is set or `time_budget` has passed, so it
    // never holds the reaper thread (which also reaps and requeues) for long.
    const std::atomic<bool>* stop = nullptr;
    std::chrono::seconds time_budget{30};
};
struct RetentionSweepResult {
    int files_released = 0;  // jobs whose files were deleted
    int files_failed = 0;    // jobs whose files could not all be deleted (retried next sweep)
    int jobs_purged = 0;     // jobs deleted entirely (results retention)
    int purge_failed = 0;    // purge candidates that could not be deleted
    bool ok = true;          // false when a phase failed with a database error (logged)
};
// One retention sweep. (1) Files: every done or failed job whose files are not deleted yet and
// are due -- retention_mode 'delete', or files_expire_at (computed from completed_at and
// retention_days when a worker without retention support finished the job) before now -- goes
// through ReleaseJobFiles. (2) Purge, only when settings.results_retention_days > 0: every done
// or failed job that finished more than that many days before now is deleted with DeleteJobData.
// Each phase takes at most options.batch_limit jobs. `now_override` replaces the database clock
// (tests). Idempotent. Never throws: errors are logged and reported in the result.
RetentionSweepResult RunRetentionSweep(
    drogon::orm::DbClientPtr db, UploadStorage& storage, const RetentionSettings& settings,
    std::optional<std::chrono::system_clock::time_point> now_override = std::nullopt,
    const RetentionSweepOptions& options = RetentionSweepOptions());

}  // namespace pareto_nbd
