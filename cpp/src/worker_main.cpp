#include <drogon/drogon.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "pareto_nbd/worker.hpp"

int main() {
    // PARETO_FAST_WORKERS / PARETO_SLOW_WORKERS: lane thread counts, each clamped to [1, 16].
    // Neither lane can be turned off -- the API sends refits and mid-sized auto uploads to the
    // slow queue whether or not anything consumes it (see ParseLaneCounts).
    const pareto_nbd::LaneCounts lanes = pareto_nbd::ParseLaneCounts(
        std::getenv("PARETO_FAST_WORKERS"), std::getenv("PARETO_SLOW_WORKERS"));
    const int lease_s = pareto_nbd::JobLeaseSeconds();
    const int heartbeat_s = pareto_nbd::HeartbeatIntervalSeconds();
    if (lease_s < 3 * heartbeat_s) {
        pareto_nbd::LogLine("worker: warning: PARETO_JOB_LEASE_S (" + std::to_string(lease_s) +
                            ") is under 3x PARETO_HEARTBEAT_S (" + std::to_string(heartbeat_s) +
                            "); live jobs may be reaped");
    }

    // One shared Drogon DB client (thread-safe) sized for every lane thread, the reaper and a
    // spare (heartbeats are fire-and-forget on the same client).
    auto db = pareto_nbd::ConnectDb(pareto_nbd::DbConnStringFromEnv(),
                                    static_cast<size_t>(lanes.fast + lanes.slow + 2));
    std::string upload_dir;
    try {
        upload_dir = pareto_nbd::ResolveUploadDir();
    } catch (const std::exception& e) {
        pareto_nbd::LogLine(std::string("worker: ") + e.what());
        return 1;
    }
    pareto_nbd::LocalDiskStorage storage(upload_dir);
    if (!db) {
        pareto_nbd::LogLine("worker: Postgres/Redis unreachable, exiting");
        return 1;
    }
    // Only api_server applies db/schema.sql. A worker that ran against an older schema would
    // write to columns that do not exist yet (or, mixed with old workers, resurrect jobs), so it
    // refuses to start until api_server has brought the schema up to this binary's version.
    // The same check (plus "is this worker too old for the database", min_worker_version) runs
    // again before claiming jobs, at most every 30 s (WorkerSchemaGate in StartLanesInto): a
    // worker overtaken by a newer api_server's migration stops claiming instead of failing jobs.
    try {
        const auto versions = pareto_nbd::ReadSchemaVersions(db);
        if (!pareto_nbd::WorkerSchemaCompatible(versions, pareto_nbd::kSchemaVersion)) {
            pareto_nbd::LogLine("worker: " + pareto_nbd::WorkerSchemaIncompatibility(
                                                 versions, pareto_nbd::kSchemaVersion));
            return 1;
        }
    } catch (const std::exception& e) {
        pareto_nbd::LogLine(std::string("worker: could not check the schema version: ") +
                            e.what());
        return 1;
    }

    std::atomic<bool> stop{false};  // never set: the process runs until killed
    // Reaper: one sweep straight away (jobs a previous worker process left 'running' when it
    // died, and queued jobs whose queue entry was lost), then every kReaperIntervalSeconds -- or
    // every quarter lease when a shorter lease is configured, so a dead job is still failed soon
    // after its lease runs out. PARETO_REQUEUE_AFTER_S (default 180 s) is how long a queued job
    // may be missing from both queues before it is re-pushed.
    pareto_nbd::ReaperConfig reaper_cfg;
    reaper_cfg.lease_seconds = lease_s;
    reaper_cfg.requeue_after_seconds = pareto_nbd::RequeueAfterSeconds();
    reaper_cfg.interval_seconds =
        (std::min)(pareto_nbd::kReaperIntervalSeconds, (std::max)(1, lease_s / 4));
    // The reaper's own Redis client (each lane's client is blocked in BLPOP), for re-enqueueing
    // queued jobs whose queue entry was lost.
    reaper_cfg.redis = pareto_nbd::ConnectRedis(pareto_nbd::RedisUriFromEnv());
    if (!reaper_cfg.redis) {
        pareto_nbd::LogLine("worker: Postgres/Redis unreachable, exiting");
        return 1;
    }
    reaper_cfg.fast_queue_key = pareto_nbd::kJobQueueKey;
    reaper_cfg.slow_queue_key = pareto_nbd::kSlowJobQueueKey;
    // Retention sweep (expired files, the optional whole-job purge) in the reaper thread, every
    // PARETO_RETENTION_SWEEP_S, in its own try/catch (RunReaperLoop).
    std::ostringstream retention_warnings;
    const pareto_nbd::RetentionSettings retention =
        pareto_nbd::RetentionSettingsFromEnv(retention_warnings);
    std::istringstream warning_lines(retention_warnings.str());
    for (std::string line; std::getline(warning_lines, line);) {
        pareto_nbd::LogLine("worker: " + line);
    }
    pareto_nbd::LogLine("worker: retention: " + pareto_nbd::DescribeRetentionSettings(retention));
    reaper_cfg.storage = &storage;
    reaper_cfg.retention = retention;
    const int reaper_interval_s = reaper_cfg.interval_seconds;
    std::thread reaper;
    std::vector<std::thread> threads;
    // Stops and joins whatever started, so no joinable std::thread is ever destroyed (which
    // would call std::terminate).
    auto stop_and_join = [&] {
        stop = true;
        for (auto& t : threads) {
            if (t.joinable()) t.join();
        }
        if (reaper.joinable()) reaper.join();
    };
    try {
        reaper = std::thread([&] { pareto_nbd::RunReaperLoop(db, reaper_cfg, stop); });
        if (!pareto_nbd::StartLanesInto(threads, lanes, db, storage, pareto_nbd::kJobQueueKey,
                                        pareto_nbd::kSlowJobQueueKey, stop,
                                        pareto_nbd::RedisUriFromEnv())) {
            pareto_nbd::LogLine("worker: Postgres/Redis unreachable, exiting");
            stop_and_join();
            return 1;
        }
    } catch (const std::exception& e) {
        pareto_nbd::LogLine(std::string("worker: could not start its threads: ") + e.what());
        stop_and_join();
        return 1;
    }
    pareto_nbd::LogLine("worker: " + std::to_string(lanes.fast) + " fast + " +
                        std::to_string(lanes.slow) + " slow lane thread(s), lease " +
                        std::to_string(lease_s) + " s, heartbeat " + std::to_string(heartbeat_s) +
                        " s, reaper every " + std::to_string(reaper_interval_s) + " s, requeue after " +
                        std::to_string(reaper_cfg.requeue_after_seconds) +
                        " s, polling for jobs...");
    for (auto& t : threads) { t.join(); }
    reaper.join();
}
