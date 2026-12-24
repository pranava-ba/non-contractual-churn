#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <drogon/nosql/RedisClient.h>
#include <drogon/orm/DbClient.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/interval.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/retention.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd {

// Job lifecycle timing. A worker refreshes jobs.heartbeat_at every kHeartbeatSeconds while it
// processes a job. The reaper fails a running job whose heartbeat (or, before the first beat,
// started_at) is older than kJobLeaseSeconds, sweeping every kReaperIntervalSeconds. The lease
// covers at least two missed beats, so a briefly slow database never reaps a live job.
inline constexpr int kHeartbeatSeconds = 30;
inline constexpr int kJobLeaseSeconds = 120;
inline constexpr int kReaperIntervalSeconds = 30;
static_assert(kJobLeaseSeconds >= 3 * kHeartbeatSeconds, "lease must cover two missed beats");

// Customers are upserted and their forecast_results inserted this many per statement.
inline constexpr size_t kResultWriteChunkSize = 5000;

// A job still 'queued' this long after creation, and on neither Redis list, is assumed to have
// lost its queue entry and is re-pushed (at most once per this interval). At most
// kRequeueBatchLimit jobs are considered per sweep.
inline constexpr int kRequeueAfterSeconds = 180;
inline constexpr size_t kRequeueBatchLimit = 500;

// The error_reason the reaper records on a job whose worker stopped heartbeating.
inline const std::string kWorkerInterruptedReason = "worker interrupted, please resubmit";

// How long MarkJobFailed waits for its UPDATE before giving up (and logging).
inline constexpr std::chrono::milliseconds kMarkFailedWait{30000};

// kHeartbeatSeconds, overridable via PARETO_HEARTBEAT_S (a whole number in [1, 3600]; anything
// else falls back to the default). Read on every call.
int HeartbeatIntervalSeconds();
// kJobLeaseSeconds, overridable via PARETO_JOB_LEASE_S (a whole number in [1, 86400]; anything
// else falls back to the default). Read on every call.
int JobLeaseSeconds();
// kRequeueAfterSeconds, overridable via PARETO_REQUEUE_AFTER_S (a whole number in [1, 86400];
// anything else falls back to the default). Read on every call.
int RequeueAfterSeconds();

// Writes `line` plus a newline to stderr as one unit, under a process-wide mutex, so lines from
// concurrent lane threads never interleave. Never throws.
void LogLine(const std::string& line) noexcept;

// Marks a job this worker still holds ('running') failed with `reason` and completed_at now();
// a job in any other status is left alone (one the reaper failed keeps the reaper's reason).
// Waits at most `wait` for the UPDATE: a row lock held elsewhere or a stalled database costs the
// caller that long, never forever. Returns true once the UPDATE ran (whether or not it matched a
// row); false, after logging, on a database error or when the wait ran out (the UPDATE may still
// run later). The bounded wait only frees the caller: a timed-out UPDATE keeps holding its pooled
// DB connection until the row lock clears and it completes. Never throws.
bool MarkJobFailed(drogon::orm::DbClientPtr db, const std::string& job_id,
                   const std::string& reason,
                   std::chrono::milliseconds wait = kMarkFailedWait) noexcept;

// How many AmortizedModel (ONNX) instances ProcessOneJob has loaded in this process. Each job
// loads at most one, on first use, shared by its cohort fit and its interval backtest. Test hook.
uint64_t AmortizedModelLoadCount();

// The JSON stored in jobs.pit_summary: {"bins":[...],"n":..,"ks":..,"ks_critical_5pct":..}, or
// "" for nullopt (stored as SQL NULL). Derived fields (the API's "calibrated") are not stored.
std::string PitSummaryJson(const std::optional<PitSummary>& pit);

// Claims the job atomically (only a 'queued' job is claimed, so a duplicate delivery, or a job
// that was failed or finished meanwhile, is skipped untouched), loads its CSV, runs the full
// estimation pipeline (ingest -> Pareto/NBD fit -> closed-form P(alive)/E[x*] -> Gamma-Gamma
// CLV), writes one forecast_results row per customer and marks the job done. The results and the
// 'done' flip commit in ONE transaction, and only while the job is still 'running' (a job the
// reaper failed meanwhile keeps no results). While it runs, a heartbeat thread refreshes
// jobs.heartbeat_at every HeartbeatIntervalSeconds(); it is stopped and joined on every exit path
// before the final status update. Never throws: every step runs inside one catch-all, and a
// failure is recorded as the job's error_reason (spec Sec6) on a job that is still 'running'.
// Marking the job failed is itself best-effort: if that also fails (e.g. job_id is not a valid
// UUID, or the database is unreachable) the error is logged and swallowed.
void ProcessOneJob(const std::string& job_id, drogon::orm::DbClientPtr db, UploadStorage& storage);

// Fails every 'running' job whose last sign of life (the later of heartbeat_at and started_at,
// or created_at for a legacy row with neither) is older than lease_seconds: status 'failed',
// error_reason kWorkerInterruptedReason, completed_at now(), and its forecast_results rows
// deleted, all in one statement. Returns how many jobs were reaped. Throws on a DB error.
int ReapStaleJobs(drogon::orm::DbClientPtr db, int lease_seconds);

// Answers "is job_id on the list queue_key?" for RequeueLostJobs: true / false, or nullopt when
// Redis could not answer. The default is IsInQueue on the sweep's Redis client.
using QueueProbe =
    std::function<std::optional<bool>(const std::string& job_id, const std::string& queue_key)>;

struct RequeueOptions {
    // At most this many candidate jobs (oldest first) per sweep.
    size_t limit = kRequeueBatchLimit;
    // Checked before each candidate: once true the sweep returns what it pushed so far.
    const std::atomic<bool>* stop = nullptr;
    // Test seam: when non-empty, only these job ids are candidates, so a test never touches
    // rows it did not create in a shared database.
    std::vector<std::string> only_job_ids;
    // Test seam: replaces the IsInQueue membership check.
    QueueProbe probe;
};

// Re-pushes lost queued jobs. Considers at most options.limit jobs (oldest first) that are
// 'queued', were created more than after_seconds ago, and were not re-pushed within the last
// after_seconds (jobs.requeued_at). Each one that is on neither fast_queue_key nor slow_queue_key
// is RPUSHed onto the lane the API would pick: IsSlowLane(fit_mode, n_customers), or, for a legacy
// job without n_customers, the slow lane only when fit_mode is 'mcmc'. requeued_at is then set.
// The first membership check that cannot be answered, or push that fails (Redis timing out or
// failing), ends the sweep -- the next sweep retries -- so a stalled Redis costs at most one
// 5-second timeout per sweep (the old code could spend up to four per candidate: LPOS, then
// LRANGE, on each of the two lane lists); so does options.stop. Duplicate delivery is harmless
// (ProcessOneJob's claim is atomic). Returns the number of jobs pushed. Throws on a DB error.
int RequeueLostJobs(drogon::orm::DbClientPtr db, drogon::nosql::RedisClientPtr redis,
                    const std::string& fast_queue_key, const std::string& slow_queue_key,
                    int after_seconds, const RequeueOptions& options);
// The same with default options except `limit`.
int RequeueLostJobs(drogon::orm::DbClientPtr db, drogon::nosql::RedisClientPtr redis,
                    const std::string& fast_queue_key, const std::string& slow_queue_key,
                    int after_seconds, size_t limit = kRequeueBatchLimit);

struct ReaperConfig {
    int lease_seconds = kJobLeaseSeconds;
    int requeue_after_seconds = kRequeueAfterSeconds;
    int interval_seconds = kReaperIntervalSeconds;
    // The re-enqueue sweep runs only when `redis` is set. It must be the reaper's own client
    // (a lane's client is blocked in BLPOP).
    drogon::nosql::RedisClientPtr redis;
    std::string fast_queue_key = kJobQueueKey;
    std::string slow_queue_key = kSlowJobQueueKey;
    // Test seam passed to RequeueOptions::only_job_ids (empty: every queued job).
    std::vector<std::string> requeue_only_job_ids;
    // The retention sweep (RunRetentionSweep) runs only when both are set: right away, then
    // every retention->sweep_seconds. `storage` must outlive the loop.
    UploadStorage* storage = nullptr;
    std::optional<RetentionSettings> retention;
    // Test seam passed to RetentionSweepOptions::only_job_ids (empty: every job).
    std::vector<std::string> retention_only_job_ids;
};

// Runs ReapStaleJobs and then RequeueLostJobs once immediately, and again every
// cfg.interval_seconds until `stop` is true (the requeue sweep also checks `stop` between
// jobs), plus the retention sweep when configured (see ReaperConfig::retention), each in its own
// try/catch. Errors are logged, never thrown.
void RunReaperLoop(drogon::orm::DbClientPtr db, const ReaperConfig& cfg,
                   const std::atomic<bool>& stop);

// One worker lane: repeatedly BLPOPs a job id from queue_key (waiting at most
// poll_timeout_seconds per attempt) and runs ProcessOneJob on it, until `stop` becomes true
// (checked between attempts, so shutdown latency is up to poll_timeout_seconds plus the job in
// flight). Each iteration, dequeue included, runs inside a catch-all: an unexpected exception
// costs at most that one iteration, never the loop or the thread. `redis` must not be shared
// with another thread's blocking pop; `db` (a Drogon client) and `storage` may be shared.
class WorkerSchemaGate;
// When `gate` is not null, the loop asks it before every dequeue and, while it says no, claims
// nothing (jobs stay queued for a compatible worker) and waits poll_timeout_seconds instead.
void RunWorkerLoop(drogon::nosql::RedisClientPtr redis, drogon::orm::DbClientPtr db,
                   UploadStorage& storage, const std::string& queue_key,
                   const std::atomic<bool>& stop, int poll_timeout_seconds = 5,
                   WorkerSchemaGate* gate = nullptr);

// Mixed-version guard: whether this worker binary (built for schema `worker_version`) may claim
// jobs. MayClaim() reads the database's schema_version row through `reader` at most once per
// `recheck` interval (cached in between, shared by all lane threads) and answers
// WorkerSchemaCompatible. While incompatible -- the database is older than the worker, or
// api_server raised min_worker_version above it -- it logs the reason loudly at every recheck.
// A failed read also means "no" (logged): a job left queued is safe, a job written with a
// mismatched schema is not. Thread-safe.
class WorkerSchemaGate {
public:
    using Reader = std::function<SchemaVersions()>;
    explicit WorkerSchemaGate(Reader reader, int worker_version = kSchemaVersion,
                              std::chrono::milliseconds recheck = std::chrono::seconds(30));
    bool MayClaim();

private:
    Reader reader_;
    const int worker_version_;
    const std::chrono::milliseconds recheck_;
    std::mutex mutex_;
    bool checked_ = false;
    bool allowed_ = false;
    std::chrono::steady_clock::time_point checked_at_;
};

struct LaneCounts {
    int fast = 2;
    int slow = 1;
};

// Parses the PARETO_FAST_WORKERS / PARETO_SLOW_WORKERS values (nullptr or "" = unset). Each is a
// whole decimal integer clamped to [1, 16]; unset or not a whole integer gives the default
// (fast 2, slow 1). Neither lane can be disabled: the API routes every refit and every mid-sized
// auto upload to the slow queue, so a slow lane must always exist (audit I2).
LaneCounts ParseLaneCounts(const char* fast_value, const char* slow_value);

// Starts counts.fast threads running RunWorkerLoop on fast_queue_key and counts.slow threads on
// slow_queue_key, each with its own Redis client connected to redis_uri. Returns the started
// threads (fast lanes first); the caller sets `stop` and joins them. If any Redis connection
// fails, no thread is started and an empty vector is returned. `db`, `storage` and `stop` must
// outlive the threads.
std::vector<std::thread> StartLanes(const LaneCounts& counts, drogon::orm::DbClientPtr db,
                                    UploadStorage& storage, const std::string& fast_queue_key,
                                    const std::string& slow_queue_key,
                                    const std::atomic<bool>& stop,
                                    const std::string& redis_uri = kTestRedisUri,
                                    int poll_timeout_seconds = 5);
// The same, but each thread is appended to the caller-owned `out` as soon as it starts, and the
// result is whether all lanes started (false: a Redis connection failed, nothing started). If
// starting a thread throws (std::system_error), the exception propagates and `out` holds the
// threads already running, so the caller can set `stop` and join them instead of letting a
// joinable std::thread be destroyed (std::terminate).
bool StartLanesInto(std::vector<std::thread>& out, const LaneCounts& counts,
                    drogon::orm::DbClientPtr db, UploadStorage& storage,
                    const std::string& fast_queue_key, const std::string& slow_queue_key,
                    const std::atomic<bool>& stop, const std::string& redis_uri,
                    int poll_timeout_seconds = 5);

// One customer's computed forecast_results values (row i belongs to cohort.customer_id[i]).
struct ForecastRow {
    double expected_purchases = 0.0;
    double p_alive = 0.0;
    double clv_point = 0.0;
    double clv_lower = 0.0;
    double clv_upper = 0.0;
    std::string data_quality;
};

// Everything ScoreCohortAndWriteResults writes for one cohort: one row per customer, plus the
// cohort-level model_params JSON that every row shares.
struct CohortForecast {
    std::vector<ForecastRow> rows;
    std::string model_params_json;
    // True only when the cohort has an amount column AND the Gamma-Gamma spend model fitted, i.e.
    // the CLV columns are real figures. Persisted as jobs.has_clv with the done flip.
    bool has_clv = false;
};

// The pure per-customer scoring step (no database access). For every customer: P(alive) and
// E[x*] over the forecast horizon, and data_quality: 'forecast_unavailable' with 0.0
// placeholders on ForecastOverflowError (pre-filtered once per cohort for x==0 customers), else
// 'insufficient_history' for x==0, else 'ok'. CLV = nu * E[x*] from a cohort Gamma-Gamma fit when
// the cohort has spend data. 0.0 CLV placeholders and, if the row would otherwise be 'ok',
// 'clv_unavailable' (a more specific flag is kept) mark a CLV that cannot be used: a non-finite
// CLV (the Gamma-Gamma posterior mean is undefined), or a repeat customer whose mean spend over
// its repeat purchases (m_bar) is <= 0 -- refund-heavy, so excluded from the Gamma-Gamma fit.
// When `intervals` is non-null with a method other than None, a scorable customer with CLV gets
// clv_lower/upper = nu * count bounds, widened to include clv_point; otherwise
// lower == upper == point. `alive` (optional) is AliveProbabilities(params, cohort), precomputed
// by a caller that also needs it for the intervals; NaN entries are unavailable forecasts. A
// vector of the wrong length is ignored.
CohortForecast ComputeCohortForecast(const CustomerFeatures& cohort, const ParetoNbdParams& params,
                                     const CountIntervals* intervals = nullptr,
                                     const std::vector<double>* alive = nullptr);

// ComputeCohortForecast, then the write: inside ONE transaction, customers are upserted and
// forecast_results inserted in chunks of kResultWriteChunkSize (ON CONFLICT (job_id, customer_id)
// DO NOTHING, so a rerun for the same job adds nothing). Any failure rolls the whole write back,
// so no partial result set survives, and propagates to the caller. Does not touch the job's own
// status (ProcessOneJob does that). Split out so tests can exercise the overflow and CLV logic
// directly with hand-picked parameters. Customer ids within one cohort must be unique (ingest
// guarantees it).
void ScoreCohortAndWriteResults(const std::string& job_id, drogon::orm::DbClientPtr db,
                                 const CustomerFeatures& cohort, const ParetoNbdParams& params,
                                 const CountIntervals* intervals = nullptr);

}  // namespace pareto_nbd
